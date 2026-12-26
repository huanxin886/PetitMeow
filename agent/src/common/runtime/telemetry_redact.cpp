#include "petit/common/runtime/telemetry.hpp"
#include "telemetry_internal.hpp"

#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/text/ascii_str.hpp"

namespace petit::common {

namespace {

bool contains_ascii_icase(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const std::size_t limit = haystack.size() - needle.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        if (ieq_ascii(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

bool contains_sensitive_hint(std::string_view text) noexcept {
    static constexpr std::array<std::string_view, 25> kHints = {
        "token",
        "secret",
        "cookie",
        "password",
        "api_key",
        "apikey",
        "cdk",
        "redeem_code",
        "redeemcode",
        "star_code",
        "starcode",
        "custom_codes",
        "customcodes",
        "online_codes",
        "onlinecodes",
        "skip_codes",
        "skipcodes",
        "uid",
        "account_id",
        "accountid",
        "user_id",
        "userid",
        "bearer ",
        "bearer\t",
        "sk-",
    };
    for (const std::string_view hint : kHints) {
        if (contains_ascii_icase(text, hint)) {
            return true;
        }
    }
    return false;
}

bool is_ident_char(unsigned char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
}

bool is_bearer_token_char(unsigned char ch) noexcept {
    return std::isalnum(ch) != 0 || ch == '.' || ch == '_' || ch == '~' ||
           ch == '+' || ch == '/' || ch == '-' || ch == '=';
}

bool is_unquoted_value_stop(std::string_view text, std::size_t pos) noexcept {
    const unsigned char ch = static_cast<unsigned char>(text[pos]);
    if (is_ascii_space(ch) || ch == ',' || ch == ';' || ch == '&' || ch == '}' || ch == ']' ||
        ch == ')' || ch == '"' || ch == '\'') {
        return true;
    }
    if (pos + 2 < text.size()) {
        const std::string_view tri = text.substr(pos, 3);
        // UTF-8 中文全角标点：，；）。
        if (tri == "\xEF\xBC\x8C" || tri == "\xEF\xBC\x9B" ||
            tri == "\xEF\xBC\x89" || tri == "\xE3\x80\x82") {
            return true;
        }
    }
    return false;
}

bool is_redacted_placeholder(std::string_view sv) noexcept {
    return sv == kRedactedSecret || sv == kRedactedDepthLimit;
}

// 递归脱敏唯一权威实现（与 Kotlin PiPipelineDeepMerger.sanitizeSensitiveSemanticFields 逐规则 1:1 对齐）：
// - depth >= 64：保守返回 "[REDACTED_DEPTH_LIMIT]"（无论 sensitive 真假，杜绝深层绕过）；
// - Object：逐项 child_sensitive = sensitive || is_sensitive_telemetry_key(k) 递归清洗；
// - Array：逐元素保持 sensitive 递归清洗；
// - 标量：!sensitive 时原样返回（scrub_free_text=true 时对字符串再过自由文本清洗）；
//   sensitive 时仅保留 null 与 ""，其余非空字符串/数值/布尔一律替换为 "[REDACTED_SECRET]"。
JsonValue sanitize_value_recursive(const JsonValue& value,
                                   bool sensitive,
                                   bool scrub_free_text,
                                   int depth) {
    if (depth >= kMaxTelemetrySanitizeDepth) {
        return JsonValue(std::string(kRedactedDepthLimit));
    }
    if (value.is_object()) {
        JsonValue out = JsonValue::object();
        for (const auto& [child_k, child_v] : value.as_object()) {
            const bool child_sensitive = sensitive || is_sensitive_telemetry_key(child_k);
            out.set(child_k, sanitize_value_recursive(child_v, child_sensitive, scrub_free_text, depth + 1));
        }
        return out;
    }
    if (value.is_array()) {
        JsonValue out = JsonValue::array();
        for (const JsonValue& item : value.as_array()) {
            out.push_back(sanitize_value_recursive(item, sensitive, scrub_free_text, depth + 1));
        }
        return out;
    }
    if (!sensitive) {
        if (scrub_free_text && value.is_string()) {
            return JsonValue(sanitize_sensitive_text(value.as_string()));
        }
        return value;
    }
    if (value.is_null() || (value.is_string() && value.as_string().empty())) {
        return value;
    }
    return JsonValue(std::string(kRedactedSecret));
}

bool is_json_tree_fully_redacted(const JsonValue& value, int depth = 0) noexcept {
    if (depth >= kMaxTelemetrySanitizeDepth) {
        return false;
    }
    if (value.is_null()) {
        return true;
    }
    if (value.is_string()) {
        return value.as_string().empty() || is_redacted_placeholder(value.as_string());
    }
    if (value.is_array()) {
        for (const JsonValue& item : value.as_array()) {
            if (!is_json_tree_fully_redacted(item, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    if (value.is_object()) {
        for (const auto& [k, v] : value.as_object()) {
            (void)k;
            if (!is_json_tree_fully_redacted(v, depth + 1)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

// 扫描单层转义字符串 `\"...\"`（位于外层 JSON 字符串内部）的闭合位置：
// - `\\\\` 代表内层字面反斜杠（步进 4）；
// - `\\\"` 代表内层转义引号（步进 4）；
// - `\"` 代表内层字符串闭合引号（停止）。
std::size_t find_escaped_quote_end(std::string_view text, std::size_t start_after_open, char quote_ch) noexcept {
    std::size_t pos = start_after_open;
    while (pos < text.size()) {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
            if (text[pos + 1] == quote_ch) {
                return pos;
            }
            if (text[pos + 1] == '\\' && pos + 3 < text.size() &&
                text[pos + 2] == '\\' && (text[pos + 3] == '\\' || text[pos + 3] == quote_ch)) {
                pos += 4;
                continue;
            }
            pos += 2;
            continue;
        }
        ++pos;
    }
    return text.size();
}

// 带引号/转义/括号嵌套深度感知的数组闭合位置扫描器，防值内含 `]` 或嵌套数组提前截断绕过。
std::size_t find_balanced_array_end(std::string_view text,
                                    std::size_t open_pos,
                                    bool escaped_quotes) noexcept {
    int depth = 0;
    char in_quote = '\0';
    bool in_escaped_quote = false;
    for (std::size_t pos = open_pos; pos < text.size(); ++pos) {
        const char ch = text[pos];
        if (in_escaped_quote) {
            if (ch == '\\' && pos + 1 < text.size()) {
                if (text[pos + 1] == in_quote) {
                    in_escaped_quote = false;
                    in_quote = '\0';
                    ++pos;
                    continue;
                }
                if (text[pos + 1] == '\\' && pos + 3 < text.size() &&
                    text[pos + 2] == '\\' && (text[pos + 3] == '\\' || text[pos + 3] == in_quote)) {
                    pos += 3;
                    continue;
                }
                ++pos;
            }
            continue;
        }
        if (in_quote != '\0') {
            if (ch == '\\' && pos + 1 < text.size()) {
                ++pos;
                continue;
            }
            if (ch == in_quote) {
                in_quote = '\0';
            }
            continue;
        }
        if (escaped_quotes && ch == '\\' && pos + 1 < text.size() &&
            (text[pos + 1] == '"' || text[pos + 1] == '\'')) {
            in_escaped_quote = true;
            in_quote = text[pos + 1];
            ++pos;
            continue;
        }
        if (ch == '"' || ch == '\'') {
            in_quote = ch;
            continue;
        }
        if (ch == '[') {
            ++depth;
        } else if (ch == ']') {
            --depth;
            if (depth == 0) {
                return pos;
            }
        }
    }
    return std::string_view::npos;
}

std::string sanitize_non_json_array_literal(std::string_view raw_arr, bool escaped_quotes, int depth) {
    if (depth >= kMaxTelemetrySanitizeDepth) {
        return std::string(kRedactedDepthLimit);
    }
    if (raw_arr.size() < 2 || raw_arr.front() != '[' || raw_arr.back() != ']') {
        return std::string(kRedactedSecret);
    }
    const std::string_view inner = raw_arr.substr(1, raw_arr.size() - 2);
    if (trim_ascii_view(inner).empty()) {
        return "[]";
    }

    std::string out;
    out.reserve(raw_arr.size() + 32u);
    out.push_back('[');

    std::size_t elem_start = 0;
    int bracket_depth = 0;
    int brace_depth = 0;
    char in_quote = '\0';
    bool in_escaped_quote = false;

    auto emit_elem = [&](std::string_view raw_elem) {
        const std::string_view trimmed = trim_ascii_view(raw_elem);
        if (trimmed.empty()) {
            return;
        }
        // 优先识别未加引号的脱敏占位符 [REDACTED_SECRET] / [REDACTED_DEPTH_LIMIT]，避免被误判为嵌套数组。
        if (is_redacted_placeholder(trimmed) || trimmed == "null") {
            out.append(trimmed);
            return;
        }
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            out.append(sanitize_non_json_array_literal(trimmed, escaped_quotes, depth + 1));
            return;
        }
        if (escaped_quotes && trimmed.size() >= 4 && trimmed[0] == '\\' &&
            (trimmed[1] == '"' || trimmed[1] == '\'') &&
            trimmed[trimmed.size() - 2] == '\\' && trimmed.back() == trimmed[1]) {
            const char q = trimmed[1];
            const std::string_view body = trimmed.substr(2, trimmed.size() - 4);
            out.push_back('\\');
            out.push_back(q);
            out.append((body.empty() || is_redacted_placeholder(body)) ? body : kRedactedSecret);
            out.push_back('\\');
            out.push_back(q);
            return;
        }
        if (trimmed.size() >= 2 && (trimmed.front() == '"' || trimmed.front() == '\'') &&
            trimmed.back() == trimmed.front()) {
            const char q = trimmed.front();
            const std::string_view body = trimmed.substr(1, trimmed.size() - 2);
            out.push_back(q);
            out.append((body.empty() || is_redacted_placeholder(body)) ? body : kRedactedSecret);
            out.push_back(q);
            return;
        }
        out.append(kRedactedSecret);
    };

    bool first = true;
    for (std::size_t pos = 0; pos <= inner.size(); ++pos) {
        const bool at_end = (pos == inner.size());
        if (!at_end) {
            const char ch = inner[pos];
            if (in_escaped_quote) {
                if (ch == '\\' && pos + 1 < inner.size()) {
                    if (inner[pos + 1] == in_quote) {
                        in_escaped_quote = false;
                        in_quote = '\0';
                        ++pos;
                        continue;
                    }
                    if (inner[pos + 1] == '\\' && pos + 3 < inner.size() &&
                        inner[pos + 2] == '\\' && (inner[pos + 3] == '\\' || inner[pos + 3] == in_quote)) {
                        pos += 3;
                        continue;
                    }
                    ++pos;
                }
                continue;
            }
            if (in_quote != '\0') {
                if (ch == '\\' && pos + 1 < inner.size()) {
                    ++pos;
                    continue;
                }
                if (ch == in_quote) {
                    in_quote = '\0';
                }
                continue;
            }
            if (escaped_quotes && ch == '\\' && pos + 1 < inner.size() &&
                (inner[pos + 1] == '"' || inner[pos + 1] == '\'')) {
                in_escaped_quote = true;
                in_quote = inner[pos + 1];
                ++pos;
                continue;
            }
            if (ch == '"' || ch == '\'') {
                in_quote = ch;
                continue;
            }
            if (ch == '[') {
                ++bracket_depth;
                continue;
            }
            if (ch == ']') {
                if (bracket_depth > 0) --bracket_depth;
                continue;
            }
            if (ch == '{') {
                ++brace_depth;
                continue;
            }
            if (ch == '}') {
                if (brace_depth > 0) --brace_depth;
                continue;
            }
            if (ch != ',' || bracket_depth != 0 || brace_depth != 0) {
                continue;
            }
        }
        if (!first) {
            out.append(",");
        }
        first = false;
        emit_elem(inner.substr(elem_start, pos - elem_start));
        elem_start = pos + 1;
    }

    out.push_back(']');
    return out;
}

void sanitize_sensitive_array_at(std::string_view text,
                                 std::size_t open_pos,
                                 bool escaped_quotes,
                                 std::string& out,
                                 std::size_t& next_i) {
    const std::size_t close_pos = find_balanced_array_end(text, open_pos, escaped_quotes);
    if (close_pos == std::string_view::npos) {
        // 未闭合数组一律保守清洗至行尾，防止省略 `]` 绕过脱敏。
        std::size_t end = open_pos + 1;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            ++end;
        }
        out.push_back('[');
        out.append(kRedactedSecret);
        next_i = end;
        return;
    }
    const std::string_view raw_arr = text.substr(open_pos, close_pos - open_pos + 1);
    if (!escaped_quotes) {
        const auto parsed = parse_json(raw_arr);
        if (parsed.ok() && parsed.value.is_array()) {
            if (is_json_tree_fully_redacted(parsed.value)) {
                out.append(raw_arr);
            } else {
                out.append(sanitize_value_recursive(parsed.value, /*sensitive=*/true,
                                                    /*scrub_free_text=*/false, 0)
                               .dump());
            }
            next_i = close_pos + 1;
            return;
        }
    }
    out.append(sanitize_non_json_array_literal(raw_arr, escaped_quotes, 0));
    next_i = close_pos + 1;
}

} // namespace

namespace detail {

JsonValue sanitize_config_ack_field(std::string_view key, const JsonValue& value) {
    // 根节点对象占第 0 层，顶层字段从第 1 层起算，与 Kotlin sanitizeSensitiveSemanticFields 对齐。
    return sanitize_value_recursive(value,
                                    is_sensitive_telemetry_key(key),
                                    /*scrub_free_text=*/false,
                                    /*depth=*/1);
}

std::string sanitize_json_payload_text(std::string_view json_payload) {
    if (!contains_sensitive_hint(json_payload)) {
        return std::string(json_payload);
    }
    const auto parsed = parse_json(json_payload);
    if (parsed.ok() && (parsed.value.is_object() || parsed.value.is_array())) {
        return sanitize_telemetry_json(parsed.value).dump();
    }
    return sanitize_sensitive_text(json_payload);
}

} // namespace detail

bool is_sensitive_telemetry_key(std::string_view key) noexcept {
    const std::string lower = to_lower_ascii(trim_ascii_view(key));
    if (lower.empty()) {
        return false;
    }
    // 排除 LLM 计数字段，避免含 "token" 子串误伤遥测统计。
    static constexpr std::array<std::string_view, 4> kSafeTokenCountKeys = {
        "prompt_tokens",
        "completion_tokens",
        "total_tokens",
        "max_tokens",
    };
    for (const std::string_view safe : kSafeTokenCountKeys) {
        if (lower == safe) {
            return false;
        }
    }
    // 与 Kotlin UnifiedRedactor.SEMANTIC_EXACT_SENSITIVE_KEYS 保持 1:1 锁步，
    // 仅精确匹配账号/玩家身份键（严禁放入 kSensitiveSubstrings，防止误伤 uid_hash/bpp_uid/uuid/*_mask_uid）。
    static constexpr std::array<std::string_view, 17> kExactSensitiveKeys = {
        "star_code",
        "visit_star_code",
        "custom_codes",
        "online_codes",
        "skip_codes",
        "starcode",
        "visitstarcode",
        "customcodes",
        "onlinecodes",
        "skipcodes",
        "uid",
        "player_uid",
        "playeruid",
        "account_id",
        "accountid",
        "user_id",
        "userid",
    };
    for (const std::string_view exact : kExactSensitiveKeys) {
        if (lower == exact) {
            return true;
        }
    }
    static constexpr std::array<std::string_view, 9> kSensitiveSubstrings = {
        "secret",
        "cookie",
        "password",
        "api_key",
        "apikey",
        "cdk",
        "redeem_code",
        "redeemcode",
        "token",
    };
    return contains_any(lower, kSensitiveSubstrings);
}

JsonValue sanitize_telemetry_value(std::string_view key, const JsonValue& value) {
    return sanitize_value_recursive(value,
                                    is_sensitive_telemetry_key(key),
                                    /*scrub_free_text=*/true,
                                    /*depth=*/0);
}

JsonValue sanitize_telemetry_json(const JsonValue& value) {
    return sanitize_value_recursive(value,
                                    /*sensitive=*/false,
                                    /*scrub_free_text=*/true,
                                    /*depth=*/0);
}

std::string sanitize_sensitive_text(std::string_view text) {
    if (text.empty() || !contains_sensitive_hint(text)) {
        return std::string(text);
    }

    auto word_boundary_before = [text](std::size_t pos) noexcept {
        return pos == 0 || !is_ident_char(static_cast<unsigned char>(text[pos - 1]));
    };

    std::string out;
    out.reserve(text.size() + 32u);
    std::size_t i = 0;
    while (i < text.size()) {
        // 1. Bearer <token>（兼容空格与制表符）
        if (word_boundary_before(i) && i + 7 <= text.size() &&
            ieq_ascii(text.substr(i, 6), "bearer") &&
            (text[i + 6] == ' ' || text[i + 6] == '\t')) {
            std::size_t j = i + 6;
            while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) {
                ++j;
            }
            if (starts_with(text.substr(j), kRedactedSecret)) {
                out.append(text.substr(i, (j - i) + kRedactedSecret.size()));
                i = j + kRedactedSecret.size();
                continue;
            }
            std::size_t k = j;
            while (k < text.size() && is_bearer_token_char(static_cast<unsigned char>(text[k]))) {
                ++k;
            }
            if (k - j >= 6u) {
                out.append(text.substr(i, j - i));
                out.append(kRedactedSecret);
                i = k;
                continue;
            }
        }

        // 2. 裸 sk-/SK-<16+> API Key（大小写不敏感，保留 >=16 长度门槛）
        if (word_boundary_before(i) && i + 19 <= text.size() &&
            ieq_ascii(text.substr(i, 3), "sk-")) {
            std::size_t k = i + 3;
            while (k < text.size() && is_ident_char(static_cast<unsigned char>(text[k]))) {
                ++k;
            }
            if (k - (i + 3) >= 16u) {
                out.append(kRedactedSecret);
                i = k;
                continue;
            }
        }

        // 3. <sensitive_key>[:=]<value>（兼容普通引号与内嵌转义 JSON `\"key\":\"val\"`）
        if (word_boundary_before(i) && std::isalpha(static_cast<unsigned char>(text[i])) != 0) {
            std::size_t key_end = i;
            while (key_end < text.size() && is_ident_char(static_cast<unsigned char>(text[key_end]))) {
                ++key_end;
            }
            const std::string_view ident = text.substr(i, key_end - i);
            if (is_sensitive_telemetry_key(ident)) {
                std::size_t p = key_end;
                bool escaped_key_quote = false;
                if (i >= 2 && text[i - 2] == '\\' && (text[i - 1] == '"' || text[i - 1] == '\'')) {
                    if (p + 1 < text.size() && text[p] == '\\' && text[p + 1] == text[i - 1]) {
                        escaped_key_quote = true;
                        p += 2;
                    }
                } else if (i > 0 && (text[i - 1] == '"' || text[i - 1] == '\'') &&
                           p < text.size() && text[p] == text[i - 1]) {
                    ++p;
                }
                while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
                    ++p;
                }
                if (p < text.size() && (text[p] == '=' || text[p] == ':')) {
                    ++p;
                    while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) {
                        ++p;
                    }
                    out.append(text.substr(i, p - i));

                    // 3a. 内嵌转义引号字符串值 `\"...\"`
                    if (p + 1 < text.size() && text[p] == '\\' &&
                        (text[p + 1] == '"' || text[p + 1] == '\'')) {
                        const char q = text[p + 1];
                        const std::size_t val_end = find_escaped_quote_end(text, p + 2, q);
                        const std::string_view inner = text.substr(p + 2, val_end - (p + 2));
                        out.push_back('\\');
                        out.push_back(q);
                        if (inner.empty() || is_redacted_placeholder(inner)) {
                            out.append(inner);
                        } else {
                            out.append(kRedactedSecret);
                        }
                        if (val_end + 1 < text.size() && text[val_end] == '\\' && text[val_end + 1] == q) {
                            out.push_back('\\');
                            out.push_back(q);
                            i = val_end + 2;
                        } else {
                            i = val_end;
                        }
                        continue;
                    }

                    // 3b. 普通引号字符串值 `"..."` / `'...'`
                    if (p < text.size() && (text[p] == '"' || text[p] == '\'')) {
                        const char q = text[p];
                        std::size_t val_end = p + 1;
                        while (val_end < text.size() && text[val_end] != q) {
                            if (text[val_end] == '\\' && val_end + 1 < text.size()) {
                                val_end += 2;
                            } else {
                                ++val_end;
                            }
                        }
                        const std::string_view inner = text.substr(p + 1, val_end - (p + 1));
                        out.push_back(q);
                        if (inner.empty() || is_redacted_placeholder(inner)) {
                            out.append(inner);
                        } else {
                            out.append(kRedactedSecret);
                        }
                        if (val_end < text.size() && text[val_end] == q) {
                            out.push_back(q);
                            i = val_end + 1;
                        } else {
                            i = val_end;
                        }
                        continue;
                    }

                    // 3c. 已脱敏占位符直通
                    if (p < text.size() && starts_with(text.substr(p), kRedactedSecret)) {
                        out.append(kRedactedSecret);
                        i = p + kRedactedSecret.size();
                        continue;
                    }

                    // 3d. 数组值（带引号/转义/嵌套括号感知，绝不整组放行）
                    if (p < text.size() && text[p] == '[') {
                        sanitize_sensitive_array_at(text, p, escaped_key_quote, out, i);
                        continue;
                    }

                    // 3e. 非引号标量值
                    std::size_t val_end = p;
                    while (val_end < text.size() && !is_unquoted_value_stop(text, val_end)) {
                        ++val_end;
                    }
                    const std::string_view val = text.substr(p, val_end - p);
                    if (val.empty() || is_redacted_placeholder(val) || val == "null") {
                        out.append(val);
                    } else {
                        out.append(kRedactedSecret);
                    }
                    i = val_end;
                    continue;
                }
            }
            out.append(ident);
            i = key_end;
            continue;
        }

        out.push_back(text[i]);
        ++i;
    }
    return out;
}

} // namespace petit::common
