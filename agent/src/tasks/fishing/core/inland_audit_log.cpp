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

constexpr std::array<std::string_view, 7> kInlineSecretKeys = {
    "authorization",
    "password",
    "passwd",
    "secret",
    "cookie",
    "token",
    "uid",
};

[[nodiscard]] bool is_ascii_upper(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return u >= static_cast<unsigned char>('A') && u <= static_cast<unsigned char>('Z');
}

[[nodiscard]] bool is_ascii_lower(char ch) noexcept {
    const unsigned char u = static_cast<unsigned char>(ch);
    return u >= static_cast<unsigned char>('a') && u <= static_cast<unsigned char>('z');
}

[[nodiscard]] char ascii_lower(char ch) noexcept {
    if (is_ascii_upper(ch)) {
        return static_cast<char>(static_cast<unsigned char>(ch) + 32u);
    }
    return ch;
}

[[nodiscard]] bool is_ascii_alpha(char ch) noexcept {
    return is_ascii_upper(ch) || is_ascii_lower(ch);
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
    return !is_ascii_space(ch) && ch != ',' && ch != ';' &&
           ch != '"' && ch != '\'' && ch != '}' && ch != ']' && ch != ')';
}

[[nodiscard]] bool is_path_hard_delim(char ch) noexcept {
    return ch == '\r' || ch == '\n' || ch == '"' || ch == '<' || ch == '>' || ch == '|' ||
           ch == ',' || ch == ';' || ch == ')' || ch == ']' || ch == '}';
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

// 判断标识符是否以 kInlineSecretKeys 之一结尾且前导为整串起点、下划线/连字符或小驼峰边界，
// 覆盖 access_token / my_secret / user_password / session_uid / accessToken，同时避免误杀 squid 等普通词。
[[nodiscard]] std::string_view match_inline_secret_keyword(std::string_view ident) noexcept {
    for (const std::string_view kw : kInlineSecretKeys) {
        if (ident.size() < kw.size()) {
            continue;
        }
        const std::size_t suffix_pos = ident.size() - kw.size();
        const bool boundary_ok =
            (suffix_pos == 0u) ||
            (ident[suffix_pos - 1u] == '_') ||
            (ident[suffix_pos - 1u] == '-') ||
            (is_ascii_lower(ident[suffix_pos - 1u]) && is_ascii_upper(ident[suffix_pos]));
        if (boundary_ok && iequals_ascii_at(ident, suffix_pos, kw)) {
            return kw;
        }
    }
    return {};
}

// 扫描单段带引号值，返回闭合引号位置（或行尾/串尾），支持反斜杠转义引号。
[[nodiscard]] std::size_t scan_quoted_value_end(std::string_view text,
                                                std::size_t open_quote_pos) noexcept {
    const char quote = text[open_quote_pos];
    std::size_t q = open_quote_pos + 1u;
    while (q < text.size()) {
        if (text[q] == '\\' && (q + 1u) < text.size()) {
            q += 2u;
            continue;
        }
        if (text[q] == quote || text[q] == '\r' || text[q] == '\n') {
            break;
        }
        ++q;
    }
    return q;
}

// 线性扫描替换内联凭据（含复合键前缀如 access_token/session_uid 与引号键值如 "token":"abc"），
// 不依赖 std::regex（规避 C++ ECMAScript 能力差异与回溯开销，保证 O(N) 线性时间）。
std::string redact_inline_secrets(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0u;
    while (i < text.size()) {
        const bool quoted_key = (text[i] == '"' || text[i] == '\'');
        const bool unquoted_start = (!quoted_key && is_word_char(text[i]) &&
                                     (i == 0u || !is_word_char(text[i - 1u])));

        if (!quoted_key && !unquoted_start) {
            out.push_back(text[i]);
            ++i;
            continue;
        }

        const std::size_t ident_start = quoted_key ? (i + 1u) : i;
        std::size_t ident_end = ident_start;
        while (ident_end < text.size() &&
               (is_word_char(text[ident_end]) || (quoted_key && text[ident_end] == '-'))) {
            ++ident_end;
        }

        std::size_t key_end = ident_end;
        if (quoted_key) {
            if (ident_end == ident_start || ident_end >= text.size() || text[ident_end] != text[i]) {
                // 非完整引号键：吐出当前引号，保留后续正文继续按常规键扫描。
                out.push_back(text[i]);
                ++i;
                continue;
            }
            key_end = ident_end + 1u;
        }

        const std::string_view ident = text.substr(ident_start, ident_end - ident_start);
        const std::string_view kw = match_inline_secret_keyword(ident);
        if (kw.empty()) {
            out.append(text.substr(i, ident_end - i));
            i = ident_end;
            continue;
        }

        std::size_t j = key_end;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
            ++j;
        }
        if (j >= text.size() || (text[j] != '=' && text[j] != ':')) {
            if (quoted_key && j > key_end) {
                out.append(text.substr(i, j - i));
                i = j;
            } else {
                out.append(text.substr(i, ident_end - i));
                i = ident_end;
            }
            continue;
        }
        ++j;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
            ++j;
        }

        if (j >= text.size()) {
            out.append(text.substr(i, j - i));
            i = j;
            continue;
        }

        bool has_value = false;
        if (text[j] == '"' || text[j] == '\'') {
            const char val_quote = text[j];
            const std::size_t q = scan_quoted_value_end(text, j);
            if (q > j + 1u) {
                has_value = true;
                j = (q < text.size() && text[q] == val_quote) ? (q + 1u) : q;
            }
        } else {
            const std::size_t val_start = j;
            while (j < text.size() && is_inline_secret_value_char(text[j])) {
                ++j;
            }
            if (j > val_start) {
                has_value = true;
                // 兼容 "Authorization: Bearer <token>" / "Basic <b64>" 两段凭据，避免第二段残留。
                if (kw == "authorization" &&
                    ((iequals_ascii_at(text, val_start, "bearer") && (val_start + 6u) == j) ||
                     (iequals_ascii_at(text, val_start, "basic") && (val_start + 5u) == j))) {
                    std::size_t k = j;
                    while (k < text.size() && (text[k] == ' ' || text[k] == '\t')) {
                        ++k;
                    }
                    if (k < text.size() && (text[k] == '"' || text[k] == '\'')) {
                        const char tok_quote = text[k];
                        const std::size_t q = scan_quoted_value_end(text, k);
                        if (q > k + 1u) {
                            j = (q < text.size() && text[q] == tok_quote) ? (q + 1u) : q;
                        }
                    } else {
                        const std::size_t tok_start = k;
                        while (k < text.size() && is_inline_secret_value_char(text[k])) {
                            ++k;
                        }
                        if (k > tok_start) {
                            j = k;
                        }
                    }
                }
            }
        }

        if (!has_value) {
            out.append(text.substr(i, j - i));
            i = j;
            continue;
        }

        out.append(ident);
        out.append("=<redacted>");
        i = j;
    }
    return out;
}

[[nodiscard]] bool starts_windows_drive_path(std::string_view text, std::size_t pos) noexcept {
    if (pos + 2u >= text.size()) {
        return false;
    }
    if (!is_ascii_alpha(text[pos]) || text[pos + 1u] != ':' ||
        (text[pos + 2u] != '\\' && text[pos + 2u] != '/')) {
        return false;
    }
    return pos == 0u || !is_word_char(text[pos - 1u]);
}

[[nodiscard]] bool starts_windows_unc_path(std::string_view text, std::size_t pos) noexcept {
    if (pos + 4u >= text.size() || text[pos] != '\\' || text[pos + 1u] != '\\') {
        return false;
    }
    if (pos > 0u && (is_word_char(text[pos - 1u]) || text[pos - 1u] == '\\')) {
        return false;
    }
    // 校验形如 \\server\share：server 段非空且后接 '\' 与非空 share 首字符，避免误伤转义序列。
    std::size_t k = pos + 2u;
    while (k < text.size() && !is_ascii_space(text[k]) && !is_path_hard_delim(text[k]) &&
           text[k] != '\\' && text[k] != '/' && text[k] != '\'') {
        ++k;
    }
    if (k == pos + 2u || (k + 1u) >= text.size() || text[k] != '\\') {
        return false;
    }
    const char share_first = text[k + 1u];
    return !is_ascii_space(share_first) && !is_path_hard_delim(share_first) &&
           share_first != '\\' && share_first != '/' && share_first != '\'';
}

[[nodiscard]] bool starts_new_path_or_uri_at(std::string_view text, std::size_t pos) noexcept {
    if (pos >= text.size()) {
        return false;
    }
    if (starts_windows_drive_path(text, pos) || starts_windows_unc_path(text, pos)) {
        return true;
    }
    if (text[pos] == '/') {
        return true;
    }
    return iequals_ascii_at(text, pos, "file://") ||
           iequals_ascii_at(text, pos, "http://") ||
           iequals_ascii_at(text, pos, "https://");
}

[[nodiscard]] bool token_ends_with_file_extension(std::string_view tok) noexcept {
    const std::size_t dot = tok.rfind('.');
    if (dot == std::string_view::npos || dot == 0u || (dot + 1u) >= tok.size()) {
        return false;
    }
    const std::size_t ext_len = tok.size() - dot - 1u;
    if (ext_len < 1u || ext_len > 6u) {
        return false;
    }
    bool has_alpha = false;
    for (std::size_t i = dot + 1u; i < tok.size(); ++i) {
        if (is_ascii_alpha(tok[i])) {
            has_alpha = true;
        } else if (!is_ascii_digit(tok[i])) {
            return false;
        }
    }
    return has_alpha;
}

// 扫描路径尾部（对齐 model_benchmark 路径脱敏边界，保证整体 O(N) 线性时间）：
// - 引号包裹时允许内部空格直到闭合引号或换行；
// - 未包裹时支持含空格的目录段（如 C:\Users\Alice Smith\shot.png、Program Files (x86)\...）
//   与含空格的文件名尾段，同时避开后续新路径、key=value 及日志报错冒号分隔符。
std::size_t scan_path_end(std::string_view text,
                          std::size_t start,
                          char enclosing_quote,
                          char space_continuation_sep) noexcept {
    const std::size_t n = text.size();
    std::size_t i = start;
    std::size_t last_seg_start = start;

    while (i < n) {
        const char ch = text[i];
        if (ch == '\r' || ch == '\n' || ch == '<' || ch == '>' || ch == '|') {
            break;
        }
        if (enclosing_quote != '\0') {
            if (ch == enclosing_quote) {
                // 单引号紧贴非空白字符（如 O'Neil）视为路径内部撇号，否则视为闭合引号。
                if (enclosing_quote == '\'' && (i + 1u) < n &&
                    !is_ascii_space(text[i + 1u]) && !is_path_hard_delim(text[i + 1u]) &&
                    text[i + 1u] != ':') {
                    ++i;
                    continue;
                }
                break;
            }
            if (ch == '"') {
                break;
            }
            ++i;
            continue;
        }

        if (is_path_hard_delim(ch)) {
            // 允许目录名中的 "(x86)\"，仅在 ')' 不紧跟路径分隔符时作为闭合定界符。
            if (ch == ')' && space_continuation_sep != '\0' && (i + 1u) < n &&
                text[i + 1u] == space_continuation_sep) {
                ++i;
                continue;
            }
            break;
        }
        if (ch == '\'') {
            if ((i + 1u) < n && !is_ascii_space(text[i + 1u]) &&
                !is_path_hard_delim(text[i + 1u])) {
                ++i;
                continue;
            }
            break;
        }
        // 路径末尾紧跟 ": " 或行尾 ':' 通常是日志报错分隔符（如 /a/b.png: not found），保留 ':'。
        if (ch == ':' && i > start) {
            if ((i + 1u) >= n || is_ascii_space(text[i + 1u])) {
                break;
            }
        }
        if (is_ascii_space(ch)) {
            if (space_continuation_sep == '\0' || ch == '\r' || ch == '\n') {
                break;
            }
            // 最多向前探测 3 个空格分隔词，检查是否仍属于含空格的同一路径目录或文件名尾段。
            constexpr int kMaxLookaheadWords = 3;
            std::size_t probe = i;
            std::size_t matched_sep_pos = std::string_view::npos;
            std::size_t first_word_end = std::string_view::npos;
            bool first_word_has_ext = false;

            for (int word_idx = 0; word_idx < kMaxLookaheadWords; ++word_idx) {
                while (probe < n && (text[probe] == ' ' || text[probe] == '\t')) {
                    ++probe;
                }
                if (probe >= n || starts_new_path_or_uri_at(text, probe)) {
                    break;
                }
                const std::size_t word_start = probe;
                bool hard_stop = false;
                bool reject_word = false;
                while (probe < n) {
                    const char pc = text[probe];
                    if (is_ascii_space(pc)) {
                        break;
                    }
                    if (pc == space_continuation_sep) {
                        matched_sep_pos = probe;
                        break;
                    }
                    if (pc == ')' && (probe + 1u) < n && text[probe + 1u] == space_continuation_sep) {
                        ++probe;
                        continue;
                    }
                    if (pc == '=') {
                        reject_word = true;
                        hard_stop = true;
                        break;
                    }
                    if (pc == ':') {
                        if ((probe + 1u) >= n || is_ascii_space(text[probe + 1u])) {
                            hard_stop = true;
                        } else {
                            reject_word = true;
                            hard_stop = true;
                        }
                        break;
                    }
                    if (is_path_hard_delim(pc) || pc == '\'') {
                        hard_stop = true;
                        break;
                    }
                    ++probe;
                }
                if (matched_sep_pos != std::string_view::npos) {
                    break;
                }
                if (!reject_word && word_idx == 0 && probe > word_start) {
                    first_word_end = probe;
                    first_word_has_ext = token_ends_with_file_extension(
                        text.substr(word_start, probe - word_start));
                }
                if (hard_stop || probe == word_start) {
                    break;
                }
            }

            if (matched_sep_pos != std::string_view::npos) {
                // 直接跳至分隔符之后，避免对同一空格目录段重复探测。
                i = matched_sep_pos + 1u;
                last_seg_start = i;
                continue;
            }
            if (first_word_end != std::string_view::npos && first_word_has_ext &&
                !token_ends_with_file_extension(text.substr(last_seg_start, i - last_seg_start))) {
                i = first_word_end;
                continue;
            }
            break;
        }
        if (ch == '\\' || ch == '/') {
            last_seg_start = i + 1u;
        }
        ++i;
    }
    return i;
}

// 替换 Windows 盘符绝对路径（含空格目录/文件名如 C:\Users\Alice Smith\shot.png）与 UNC 路径（\\nas\share\a.png）。
std::string redact_windows_paths(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0u;
    while (i < text.size()) {
        const char prev_quote =
            (i > 0u && (text[i - 1u] == '"' || text[i - 1u] == '\'')) ? text[i - 1u] : '\0';

        if (starts_windows_drive_path(text, i)) {
            const char sep = text[i + 2u];
            const std::size_t j = scan_path_end(text, i + 3u, prev_quote, sep);
            out.append("<path>");
            i = j;
            continue;
        }
        if (starts_windows_unc_path(text, i)) {
            const std::size_t j = scan_path_end(text, i + 2u, prev_quote, '\\');
            out.append("<path>");
            i = j;
            continue;
        }
        out.push_back(text[i]);
        ++i;
    }
    return out;
}

// 替换 file:// 本地文件 URI（如 file:///home/user/shot.png）与至少包含两段非空路径分量的 POSIX 绝对路径，
// 跳过相对路径 ./a/b、比值 1/2 及 http(s):// 等非文件 URL。
std::string redact_posix_paths(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0u;
    while (i < text.size()) {
        const char prev_quote =
            (i > 0u && (text[i - 1u] == '"' || text[i - 1u] == '\'')) ? text[i - 1u] : '\0';

        if ((i == 0u || !is_word_char(text[i - 1u])) && iequals_ascii_at(text, i, "file://")) {
            const std::size_t body_start = i + 7u;
            if (body_start < text.size() && !is_ascii_space(text[body_start]) &&
                !is_path_hard_delim(text[body_start]) && text[body_start] != '\'') {
                const bool backslash_drive =
                    (body_start + 3u) < text.size() && text[body_start] == '/' &&
                    is_ascii_alpha(text[body_start + 1u]) && text[body_start + 2u] == ':' &&
                    text[body_start + 3u] == '\\';
                const std::size_t j = scan_path_end(
                    text, body_start, prev_quote, backslash_drive ? '\\' : '/');
                bool has_sep = false;
                bool has_non_sep = false;
                for (std::size_t k = body_start; k < j; ++k) {
                    if (text[k] == '/' || text[k] == '\\') {
                        has_sep = true;
                    } else {
                        has_non_sep = true;
                    }
                }
                if (has_sep && has_non_sep) {
                    out.append("<path>");
                    i = j;
                    continue;
                }
            }
        }

        if (text[i] == '/' &&
            (i == 0u || (!is_word_char(text[i - 1u]) && text[i - 1u] != '.' &&
                         text[i - 1u] != '/' && text[i - 1u] != ':'))) {
            const std::size_t j = scan_path_end(text, i, prev_quote, '\0');
            std::size_t segments = 0u;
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
    // 先于 Windows 盘符路径处理 file:// URI，确保 file:///C:/... 整体归约成单个 "<path>"。
    std::string stage2 = redact_posix_paths(stage1);
    return redact_windows_paths(stage2);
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
