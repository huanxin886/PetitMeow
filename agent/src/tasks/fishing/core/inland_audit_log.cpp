#include "petit/inland_audit_log.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <utility>

namespace petit {

namespace {

constexpr std::array<std::string_view, 11> kSensitiveKeyMarkers = {
    "uid",
    "token",
    "secret",
    "password",
    "passwd",
    "cookie",
    "authorization",
    "path",
    "image",
    "frame",
    "screenshot",
};

constexpr std::array<std::string_view, 6> kInlineSecretKeys = {
    "authorization",
    "password",
    "passwd",
    "secret",
    "cookie",
    "token",
};

[[nodiscard]] char ascii_lower(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u >= static_cast<unsigned char>('A') && u <= static_cast<unsigned char>('Z')) {
        return static_cast<char>(u + 32u);
    }
    return ch;
}

[[nodiscard]] bool is_ascii_alpha(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return (u >= static_cast<unsigned char>('A') && u <= static_cast<unsigned char>('Z')) ||
           (u >= static_cast<unsigned char>('a') && u <= static_cast<unsigned char>('z'));
}

[[nodiscard]] bool is_ascii_digit(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return u >= static_cast<unsigned char>('0') && u <= static_cast<unsigned char>('9');
}

[[nodiscard]] bool is_word_char(char ch) noexcept {
    return is_ascii_alpha(ch) || is_ascii_digit(ch) || ch == '_';
}

[[nodiscard]] bool is_ascii_space(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f';
}

[[nodiscard]] bool is_inline_secret_value_char(char ch) noexcept {
    return !is_ascii_space(ch) && ch != ',' && ch != ';';
}

[[nodiscard]] bool iequals_ascii_at(std::string_view text,
                                    std::size_t pos,
                                    std::string_view needle) noexcept {
    if (pos + needle.size() > text.size()) {
        return false;
    }
    for (std::size_t i = 0; i < needle.size(); ++i) {
        if (ascii_lower(text[pos + i]) != ascii_lower(needle[i])) {
            return false;
        }
    }
    return true;
}

// 线性扫描替换内联凭据（token/secret/password/passwd/authorization/cookie =|: <val>），
// 不依赖 std::regex（规避 C++ ECMAScript 不支持 (?i)/(?<!...) 及潜在回溯开销）。
std::string redact_inline_secrets(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const bool word_start = (i == 0u || !is_word_char(text[i - 1u]));
        bool matched = false;
        if (word_start) {
            for (const std::string_view kw : kInlineSecretKeys) {
                if (!iequals_ascii_at(text, i, kw)) {
                    continue;
                }
                const std::size_t key_end = i + kw.size();
                if (key_end < text.size() && is_word_char(text[key_end])) {
                    continue;
                }
                std::size_t j = key_end;
                while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
                    ++j;
                }
                if (j >= text.size() || (text[j] != '=' && text[j] != ':')) {
                    continue;
                }
                ++j;
                while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
                    ++j;
                }
                const std::size_t val_start = j;
                while (j < text.size() && is_inline_secret_value_char(text[j])) {
                    ++j;
                }
                if (j == val_start) {
                    continue;
                }
                // 兼容 "Authorization: Bearer <token>" 两段凭据，避免第二段裸 token 残留在日志中。
                if (kw == "authorization" &&
                    iequals_ascii_at(text, val_start, "bearer") &&
                    (val_start + 6u) == j) {
                    std::size_t k = j;
                    while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) {
                        ++k;
                    }
                    const std::size_t tok_start = k;
                    while (k < text.size() && is_inline_secret_value_char(text[k])) {
                        ++k;
                    }
                    if (k > tok_start) {
                        j = k;
                    }
                }
                out.append(text.substr(i, kw.size()));
                out.append("=<redacted>");
                i = j;
                matched = true;
                break;
            }
        }
        if (!matched) {
            out.push_back(text[i]);
            ++i;
        }
    }
    return out;
}

// 替换 Windows 盘符绝对路径（如 C:\Users\...\shot.png 或 D:/Work/...）为 "<path>"。
std::string redact_windows_paths(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const bool word_start = (i == 0u || !is_word_char(text[i - 1u]));
        if (word_start &&
            i + 2u < text.size() &&
            is_ascii_alpha(text[i]) &&
            text[i + 1u] == ':' &&
            (text[i + 2u] == '\\' || text[i + 2u] == '/')) {
            std::size_t j = i + 3u;
            while (j < text.size() && !is_ascii_space(text[j]) &&
                   text[j] != '"' && text[j] != '\'') {
                ++j;
            }
            out.append("<path>");
            i = j;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

// 替换至少包含两段非空路径分量的 POSIX 绝对路径（如 /home/user/a.png）为 "<path>"，
// 跳过相对路径 ./a/b、比值 1/2 及 URL 协议头 https://...。
std::string redact_posix_paths(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '/' &&
            (i == 0u || (!is_word_char(text[i - 1u]) && text[i - 1u] != '.' &&
                         text[i - 1u] != '/' && text[i - 1u] != ':'))) {
            std::size_t j = i;
            while (j < text.size() && !is_ascii_space(text[j]) &&
                   text[j] != '"' && text[j] != '\'') {
                ++j;
            }
            std::size_t segments = 0;
            std::size_t k = i;
            while (k < j) {
                while (k < j && text[k] == '/') {
                    ++k;
                }
                if (k < j) {
                    ++segments;
                    while (k < j && text[k] != '/') {
                        ++k;
                    }
                }
            }
            if (segments >= 2u) {
                out.append("<path>");
                i = j;
                continue;
            }
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

double current_wall_time_rounded_ms() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return static_cast<double>(ms) / 1000.0;
}

std::string make_default_sid() {
    static std::atomic<std::uint64_t> g_sid_seq{0};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    const std::uint64_t idx = g_sid_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
    return "fish-" + std::to_string(ms) + "-" + std::to_string(idx);
}

double round_1(double v) noexcept {
    return std::isfinite(v) ? (std::round(v * 10.0) / 10.0) : 0.0;
}

} // namespace

bool is_inland_audit_enabled(const JsonValue* value) noexcept {
    return value != nullptr && value->is_bool() && value->as_bool(false);
}

bool is_inland_audit_enabled(const JsonValue& params, std::string_view key) noexcept {
    if (!params.is_object()) {
        return false;
    }
    return is_inland_audit_enabled(params.find(key));
}

InlandAuditLogger::InlandAuditLogger(InlandAuditConfig cfg, SinkCallback sink)
    : cfg_(std::move(cfg)),
      sink_(std::move(sink)),
      enabled_(cfg_.enabled),
      sid_(cfg_.sid.empty() ? make_default_sid() : cfg_.sid) {}

int InlandAuditLogger::count(std::string_view key) const noexcept {
    const auto it = counts_.find(key);
    return (it != counts_.end()) ? it->second : 0;
}

bool InlandAuditLogger::is_sensitive_key(std::string_view key) noexcept {
    if (key.empty()) {
        return false;
    }
    for (const std::string_view marker : kSensitiveKeyMarkers) {
        if (marker.size() > key.size()) {
            continue;
        }
        const std::size_t max_start = key.size() - marker.size();
        for (std::size_t pos = 0; pos <= max_start; ++pos) {
            if (iequals_ascii_at(key, pos, marker)) {
                return true;
            }
        }
    }
    return false;
}

std::string InlandAuditLogger::redact_string(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    std::string stage1 = redact_inline_secrets(text);
    std::string stage2 = redact_windows_paths(stage1);
    return redact_posix_paths(stage2);
}

JsonValue InlandAuditLogger::sanitize_json(const JsonValue& value, std::string_view key) {
    if (!key.empty() && is_sensitive_key(key)) {
        return JsonValue("<redacted>");
    }
    switch (value.type()) {
    case JsonValue::Type::Null:
    case JsonValue::Type::Bool:
    case JsonValue::Type::Number:
        return value;
    case JsonValue::Type::String:
        return JsonValue(redact_string(value.as_string()));
    case JsonValue::Type::Array: {
        JsonValue::Array out;
        out.reserve(value.as_array().size());
        for (const auto& item : value.as_array()) {
            out.push_back(sanitize_json(item, {}));
        }
        return JsonValue(std::move(out));
    }
    case JsonValue::Type::Object: {
        JsonValue::Object out;
        for (const auto& [k, v] : value.as_object()) {
            out.emplace(k, sanitize_json(v, k));
        }
        return JsonValue(std::move(out));
    }
    }
    return JsonValue(nullptr);
}

void InlandAuditLogger::bump_count(std::string_view key, int delta) {
    if (key.empty() || delta == 0) {
        return;
    }
    const auto it = counts_.find(key);
    if (it != counts_.end()) {
        it->second += delta;
    } else {
        counts_.emplace(std::string(key), delta);
    }
}

bool InlandAuditLogger::emit(std::string_view ev, const JsonValue::Object& fields) {
    if (!enabled_) {
        return false;
    }
    try {
        ++seq_;
        JsonValue payload = JsonValue::object();
        payload.set("ev", std::string(ev));
        payload.set("t", current_wall_time_rounded_ms());
        payload.set("seq", static_cast<std::int64_t>(seq_));
        payload.set("sid", sid_);
        payload.set("cast", cast_);
        for (const auto& [k, v] : fields) {
            payload.set(k, v);
        }
        const JsonValue sanitized = sanitize_json(payload);
        std::string line(kLogPrefix);
        line += sanitized.dump();
        if (sink_) {
            sink_(line);
        }
        return true;
    } catch (...) {
        // PR #1535：审计日志仅为诊断用途，任何异常必须立即自闭，绝不阻断钓鱼主流程。
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::emit_session_start() {
    if (!enabled_) {
        return false;
    }
    try {
        JsonValue::Object fields;
        fields.emplace("strategy", cfg_.strategy);
        fields.emplace("quality", cfg_.target_quality);
        fields.emplace("route", cfg_.route);
        fields.emplace("patrol", cfg_.patrol_mode);
        fields.emplace("water_edge", cfg_.water_edge ? 1 : 0);
        fields.emplace("approach_shore", cfg_.approach_shore ? 1 : 0);
        fields.emplace("motion_lead", cfg_.motion_lead ? 1 : 0);
        return emit("session_start", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::note_scan(double now_s,
                                  std::string_view signature,
                                  int detected_count,
                                  int castable_count,
                                  int ready_count,
                                  bool can_scan,
                                  std::string_view skip_reason,
                                  const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        if (can_scan) {
            bump_count("scan_loops");
            bump_count("fish_seen", std::max(0, detected_count));
            if (detected_count == 0) {
                bump_count("no_fish");
            }
        } else {
            bump_count("scan_skipped");
            if (!skip_reason.empty()) {
                bump_count(std::string("scan_skip_") + std::string(skip_reason));
            }
        }
        if (can_scan && detected_count > 0 && castable_count == 0) {
            bump_count("all_filtered");
        }
        if (can_scan && castable_count > 0 && ready_count == 0) {
            bump_count("no_ready");
        }

        const double ts = std::isfinite(now_s) ? now_s : 0.0;
        if (has_last_scan_) {
            const double age = ts - last_scan_at_s_;
            if (signature == last_scan_sig_ && age < kScanHeartbeatS) {
                return false;
            }
            if (age < kScanMinIntervalS) {
                return false;
            }
        }
        has_last_scan_ = true;
        last_scan_at_s_ = ts;
        last_scan_sig_.assign(signature.data(), signature.size());
        bump_count("scan_logs");

        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("can_scan", JsonValue(can_scan));
        fields.insert_or_assign("detected", JsonValue(detected_count));
        fields.insert_or_assign("castable", JsonValue(castable_count));
        fields.insert_or_assign("ready", JsonValue(ready_count));
        if (!skip_reason.empty()) {
            fields.insert_or_assign("skip_reason", JsonValue(std::string(skip_reason)));
        }
        return emit("scan", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::note_patrol(double now_s,
                                    std::string_view signature,
                                    std::string_view status,
                                    const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        bump_count("patrol_loops");
        bump_count(std::string("patrol_") +
                   (status.empty() ? std::string("unknown") : std::string(status)));

        const double ts = std::isfinite(now_s) ? now_s : 0.0;
        if (has_last_patrol_) {
            const double age = ts - last_patrol_at_s_;
            if (signature == last_patrol_sig_ && age < kPatrolHeartbeatS) {
                return false;
            }
            if (age < kPatrolMinIntervalS) {
                return false;
            }
        }
        has_last_patrol_ = true;
        last_patrol_at_s_ = ts;
        last_patrol_sig_.assign(signature.data(), signature.size());
        bump_count("patrol_logs");

        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("status", JsonValue(std::string(status)));
        return emit("patrol", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::note_confirm(double now_s,
                                     bool ok,
                                     std::string_view stage,
                                     std::string_view result,
                                     const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        bump_count("confirm_attempts");
        bump_count(ok ? "confirm_ok" : "confirm_fail");
        if (!ok) {
            const double ts = std::isfinite(now_s) ? now_s : 0.0;
            if (has_last_confirm_fail_ && (ts - last_confirm_fail_at_s_) < kConfirmFailMinIntervalS) {
                return false;
            }
            has_last_confirm_fail_ = true;
            last_confirm_fail_at_s_ = ts;
        }
        bump_count("confirm_logs");

        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("ok", JsonValue(ok));
        if (!stage.empty()) {
            fields.insert_or_assign("stage", JsonValue(std::string(stage)));
        }
        if (!result.empty()) {
            fields.insert_or_assign("result", JsonValue(std::string(result)));
        }
        return emit("confirm", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::note_approach(bool ok,
                                      int moved_pulses,
                                      double cum_dx,
                                      double cum_dy,
                                      bool hit_airwall,
                                      std::string_view cause,
                                      const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        bump_count("approach_attempts");
        if (ok) {
            bump_count("approach_ok");
        } else {
            bump_count("approach_fail");
            if (!cause.empty()) {
                bump_count(std::string("approach_") + std::string(cause));
            }
        }
        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("ok", JsonValue(ok));
        fields.insert_or_assign("pulses", JsonValue(moved_pulses));
        fields.insert_or_assign("dx", JsonValue(round_1(cum_dx)));
        fields.insert_or_assign("dy", JsonValue(round_1(cum_dy)));
        fields.insert_or_assign("airwall", JsonValue(hit_airwall));
        fields.insert_or_assign("cause", cause.empty() ? JsonValue(nullptr) : JsonValue(std::string(cause)));
        return emit("approach", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::begin_cast(std::string_view target_source,
                                   bool chained,
                                   const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        ++cast_;
        bump_count("cast_attempts");
        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign(
            "target_src", target_source.empty() ? JsonValue(nullptr) : JsonValue(std::string(target_source)));
        fields.insert_or_assign("chained", JsonValue(chained));
        return emit("cast_start", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::note_cast_end(std::string_view outcome,
                                      std::string_view cause,
                                      bool early,
                                      bool chained,
                                      bool recast_used,
                                      const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        bump_count("cast_end");
        bump_count(std::string("cast_outcome_") + std::string(outcome));
        if (early) {
            bump_count("early_end");
        }
        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("result", JsonValue(std::string(outcome)));
        fields.insert_or_assign("try", JsonValue(cast_));
        fields.insert_or_assign("cause", cause.empty() ? JsonValue(nullptr) : JsonValue(std::string(cause)));
        fields.insert_or_assign("early", JsonValue(early));
        fields.insert_or_assign("chained", JsonValue(chained));
        fields.insert_or_assign("recast_used", JsonValue(recast_used));
        return emit("cast_end", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

bool InlandAuditLogger::finish_summary(std::string_view ending,
                                       std::string_view stop_reason,
                                       bool runtime_stopped,
                                       int casts,
                                       int catches,
                                       int eats,
                                       std::string_view summary_text,
                                       const JsonValue::Object& extra_fields) {
    if (!enabled_) {
        return false;
    }
    try {
        JsonValue counters = JsonValue::object();
        counters.set("casts", casts);
        counters.set("catches", catches);
        counters.set("eats", eats);
        counters.set("stop_reason", stop_reason.empty() ? JsonValue(nullptr) : JsonValue(std::string(stop_reason)));

        JsonValue audit_counts = JsonValue::object();
        for (const auto& [k, v] : counts_) {
            audit_counts.set(k, v);
        }
        JsonValue audit_meta = JsonValue::object();
        audit_meta.set("events", static_cast<std::int64_t>(seq_));
        audit_meta.set("counts", std::move(audit_counts));

        JsonValue::Object fields = extra_fields;
        fields.insert_or_assign("ending", JsonValue(std::string(ending)));
        fields.insert_or_assign(
            "stop", stop_reason.empty() ? JsonValue(nullptr) : JsonValue(std::string(stop_reason)));
        fields.insert_or_assign("stopped", JsonValue(runtime_stopped));
        fields.insert_or_assign(
            "summary", summary_text.empty() ? JsonValue(nullptr) : JsonValue(std::string(summary_text)));
        fields.insert_or_assign("counters", std::move(counters));
        fields.insert_or_assign("audit", std::move(audit_meta));
        fields.insert_or_assign("strategy", JsonValue(cfg_.strategy));
        fields.insert_or_assign("target_quality", JsonValue(cfg_.target_quality));
        fields.insert_or_assign("route", JsonValue(cfg_.route));
        fields.insert_or_assign("patrol_mode", JsonValue(cfg_.patrol_mode));
        fields.insert_or_assign("water_edge", JsonValue(cfg_.water_edge ? 1 : 0));
        fields.insert_or_assign("approach_shore", JsonValue(cfg_.approach_shore ? 1 : 0));
        fields.insert_or_assign("motion_lead", JsonValue(cfg_.motion_lead ? 1 : 0));
        return emit("summary", fields);
    } catch (...) {
        enabled_ = false;
        return false;
    }
}

} // namespace petit
