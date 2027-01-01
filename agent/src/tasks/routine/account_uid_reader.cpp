#include "petit/account_uid_reader.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <random>
#include <system_error>

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

namespace {

bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

bool is_ascii_alpha(char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

// 在单个字符串中查找带标签的 UID（支持 UID:/ID:/1D:/LD: 及常见中英文分隔符）
UidTextMatch find_labelled_uid_digits(std::string_view text) {
    const std::size_t n = text.size();
    for (std::size_t i = 0; i < n; ++i) {
        // 匹配可选前导 U/u/J/j/V/v + (I/i/L/l/1) + (D/d)
        std::size_t pos = i;
        if (i > 0 && is_ascii_alpha(text[i - 1])) continue;
        const char c0 = text[pos];
        if (c0 == 'U' || c0 == 'u' || c0 == 'J' || c0 == 'j' || c0 == 'V' || c0 == 'v') {
            ++pos;
            if (pos >= n) continue;
        }
        const char c1 = text[pos];
        if (!(c1 == 'I' || c1 == 'i' || c1 == 'L' || c1 == 'l' || c1 == '1')) continue;
        ++pos;
        if (pos >= n) continue;
        const char c2 = text[pos];
        if (!(c2 == 'D' || c2 == 'd')) continue;
        ++pos;

        // 跳过空白与常见分隔符（: ; . - 及 UTF-8 全角冒号 \xEF\xBC\x9A）
        while (pos < n) {
            if (text[pos] == ' ' || text[pos] == '\t' || text[pos] == ':' ||
                text[pos] == ';' || text[pos] == '.' || text[pos] == '-') {
                ++pos;
            } else if (pos + 2 < n &&
                       static_cast<unsigned char>(text[pos]) == 0xEF &&
                       static_cast<unsigned char>(text[pos + 1]) == 0xBC &&
                       static_cast<unsigned char>(text[pos + 2]) == 0x9A) {
                pos += 3;
            } else {
                break;
            }
        }

        // 读取连续数字串
        const std::size_t d_start = pos;
        while (pos < n && is_ascii_digit(text[pos])) {
            ++pos;
        }
        const std::size_t d_len = pos - d_start;
        if (d_len > 0) {
            // 严格 9 位校验：截断 (<9) 或尾部噪声 (>=10) 标记为 MalformedOrTruncated，防止 #449 / #731 串账
            if (d_len == AccountUidReader::kUidExactLength) {
                return UidTextMatch{AccountUidStatus::Recognized, std::string(text.substr(d_start, d_len))};
            }
            return UidTextMatch{AccountUidStatus::MalformedOrTruncated, {}};
        }
    }
    return UidTextMatch{AccountUidStatus::NoLabel, {}};
}

std::mutex g_uid_exec_mu;
std::string g_resolved_exec_key;
std::string g_last_nolabel_exec_key;
std::chrono::steady_clock::time_point g_last_nolabel_at{};
constexpr auto kNoLabelRetryCooldown = std::chrono::seconds(30);

std::mutex g_salt_file_mu;

constexpr std::size_t kMinSaltLength = 32;
constexpr std::size_t kMaxSaltFileBytes = 4096;

bool is_ascii_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool is_valid_salt_content(std::string_view text) noexcept {
    if (text.size() < kMinSaltLength || text.size() > kMaxSaltFileBytes) {
        return false;
    }
    for (unsigned char ch : text) {
        if (ch < 0x21u || ch > 0x7Eu) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> read_valid_salt_file(const std::filesystem::path& salt_file) {
    std::error_code ec;
    if (salt_file.empty() || !std::filesystem::is_regular_file(salt_file, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream ifs(salt_file, std::ios::binary);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    // 限制读取上限，防止损坏超大文件触发异常分配。
    std::string raw(kMaxSaltFileBytes + 1u, '\0');
    ifs.read(raw.data(), static_cast<std::streamsize>(raw.size()));
    if (ifs.bad()) {
        return std::nullopt;
    }
    const std::streamsize got = ifs.gcount();
    if (got <= 0 || static_cast<std::size_t>(got) > kMaxSaltFileBytes) {
        return std::nullopt;
    }
    raw.resize(static_cast<std::size_t>(got));

    std::size_t begin = 0;
    while (begin < raw.size() && is_ascii_ws(raw[begin])) {
        ++begin;
    }
    std::size_t end = raw.size();
    while (end > begin && is_ascii_ws(raw[end - 1])) {
        --end;
    }
    const std::string_view trimmed(raw.data() + begin, end - begin);
    if (!is_valid_salt_content(trimmed)) {
        return std::nullopt;
    }
    return std::string(trimmed);
}

std::string generate_random_hex_salt() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string salt;
    salt.reserve(64);
    for (int i = 0; i < 32; ++i) {
        const auto byte = static_cast<std::uint8_t>(rd() & 0xFFu);
        salt.push_back(kHex[(byte >> 4) & 0xFu]);
        salt.push_back(kHex[byte & 0xFu]);
    }
    return salt;
}

void set_salt_error(std::string* error_out, std::string msg) {
    if (error_out != nullptr) {
        *error_out = std::move(msg);
    }
}

} // namespace

Rect AccountUidReader::uid_ocr_roi(const CoordMapper& mapper) {
    // 上游 UID_OCR_REF_BOX = (240, 40) @ 1280x720，锚定右下角
    const RoiSpec spec{Anchor::BottomRight, -240.0, -40.0, 240.0, 40.0};
    return mapper.map_roi(spec).clamped(mapper.frame_width(), mapper.frame_height());
}

bool AccountUidReader::is_valid_game_uid(std::string_view text) {
    if (text.size() != kUidExactLength) return false;
    for (char c : text) {
        if (!is_ascii_digit(c)) return false;
    }
    return true;
}

UidTextMatch AccountUidReader::parse_uid_from_texts(const std::vector<std::string>& texts) {
    if (texts.empty()) return {};

    bool saw_malformed = false;
    std::string joined;
    for (const auto& t : texts) {
        const std::string c = common::compact_ascii_ws(t);
        if (c.empty()) continue;
        const auto hit = find_labelled_uid_digits(c);
        if (hit.status == AccountUidStatus::Recognized) {
            return hit;
        }
        if (hit.status == AccountUidStatus::MalformedOrTruncated) {
            saw_malformed = true;
        }
        joined += c;
    }
    if (!joined.empty()) {
        const auto hit = find_labelled_uid_digits(joined);
        if (hit.status == AccountUidStatus::Recognized) {
            return hit;
        }
        if (hit.status == AccountUidStatus::MalformedOrTruncated) {
            saw_malformed = true;
        }
    }
    if (saw_malformed) {
        return UidTextMatch{AccountUidStatus::MalformedOrTruncated, {}};
    }
    return {};
}

std::optional<std::string> AccountUidReader::extract_uid_from_texts(const std::vector<std::string>& texts) {
    const auto parsed = parse_uid_from_texts(texts);
    if (parsed.status == AccountUidStatus::Recognized && !parsed.uid.empty()) {
        return parsed.uid;
    }
    return std::nullopt;
}

std::string AccountUidReader::sha256_hex(std::string_view input) {
    return common::sha256_hex_lower(input);
}

std::string AccountUidReader::hash_uid_with_salt(std::string_view uid, std::string_view salt) {
    if (!is_valid_game_uid(uid) || salt.empty()) {
        return "unrecognized";
    }
    std::string payload;
    payload.reserve(salt.size() + 1 + uid.size());
    payload.append(salt);
    payload.push_back(':');
    payload.append(uid);
    return "acct_" + sha256_hex(payload).substr(0, 16);
}

std::filesystem::path AccountUidReader::resolve_salt_path(const std::filesystem::path& fallback_dir) {
    if (const auto env_salt = common::get_runtime_env("PETIT_ACCOUNT_SALT_FILE");
        env_salt.has_value() && !env_salt->empty()) {
        return std::filesystem::path(*env_salt);
    }
    if (const auto user_dir = common::get_runtime_env("PI_USER_DATA_DIR");
        user_dir.has_value() && !user_dir->empty()) {
        return std::filesystem::path(*user_dir) / "account_salt.bin";
    }
    if (!fallback_dir.empty()) {
        return fallback_dir / "account_salt.bin";
    }
    return {};
}

std::string AccountUidReader::load_or_create_local_salt(const std::filesystem::path& salt_file,
                                                        std::string* error_out) {
    if (error_out != nullptr) {
        error_out->clear();
    }
    if (salt_file.empty()) {
        return generate_random_hex_salt();
    }

    // 进程内加锁串行化“读取-生成-原子写”，防止并发线程生成两份不同盐值导致同 UID 哈希分叉。
    std::lock_guard<std::mutex> lock(g_salt_file_mu);
    if (const auto existing = read_valid_salt_file(salt_file); existing.has_value()) {
        return *existing;
    }

    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(salt_file, ec);
    if (st.type() == std::filesystem::file_type::directory) {
        set_salt_error(error_out, "account_salt_target_is_directory");
        return {};
    }

    // 若主盐文件缺失或损坏，优先从同目录 Kotlin AtomicFileStore 维护的 .bak 备份恢复原盐，
    // 防止凭空生成新盐导致既有 acct_<16hex> 账号账本失联。
    std::filesystem::path bak_path = salt_file;
    bak_path += ".bak";
    const auto recovered_from_bak = read_valid_salt_file(bak_path);

    // 仅当目标明确为 not_found（且无权限/IO/悬空符号链接等异常）时才允许首次新建；
    // 其余情形无合法 .bak 时一律 fail-closed 保留现场，严禁覆写原盐导致旧账号失联。
    const bool explicitly_not_found =
        (st.type() == std::filesystem::file_type::not_found) &&
        (!ec || ec == std::errc::no_such_file_or_directory);
    if (!explicitly_not_found && !recovered_from_bak.has_value()) {
        if (ec && ec != std::errc::no_such_file_or_directory) {
            set_salt_error(error_out, "account_salt_stat_failed: " + ec.message());
        } else {
            set_salt_error(error_out, "account_salt_corrupt_without_valid_bak");
        }
        return {};
    }

    if (salt_file.has_parent_path()) {
        ec.clear();
        std::filesystem::create_directories(salt_file.parent_path(), ec);
        if (ec) {
            set_salt_error(error_out, "account_salt_mkdir_failed: " + ec.message());
            return {};
        }
    }

    const std::string salt = recovered_from_bak.has_value() ? *recovered_from_bak : generate_random_hex_salt();
    common::TempFileGuard tmp_guard(common::make_unique_temp_path(salt_file));

    if (!common::write_temp_file(tmp_guard.path, salt.data(), salt.size(), common::AtomicWriteMode::Durable)) {
        if (const auto raced = read_valid_salt_file(salt_file); raced.has_value()) {
            return *raced;
        }
        set_salt_error(error_out, "account_salt_temp_write_failed");
        return {};
    }

    // 替换前再次复核磁盘，避免覆盖跨进程（如 Kotlin 侧）在窗口期内刚写入的有效盐值。
    if (const auto raced = read_valid_salt_file(salt_file); raced.has_value()) {
        return *raced;
    }

    if (!common::atomic_replace_file(tmp_guard.path, salt_file, common::AtomicWriteMode::Durable)) {
        if (const auto raced = read_valid_salt_file(salt_file); raced.has_value()) {
            return *raced;
        }
        set_salt_error(error_out, "account_salt_atomic_replace_failed");
        return {};
    }
    tmp_guard.commit();

    // 首次新建主盐时同步原子写入 .bak（与 Kotlin AtomicFileStore 契约对齐），避免由 C++ 率先建盐的设备终身缺备份。
    if (!recovered_from_bak.has_value() && !read_valid_salt_file(bak_path).has_value()) {
        std::string ignored_bak_err;
        (void)common::write_file_atomic(
            bak_path, salt, common::AtomicWriteMode::Durable, &ignored_bak_err, /*create_parent_dirs=*/false);
    }
    return salt;
}

AccountUidDetection AccountUidReader::detect_account_hash(TaskContext& ctx,
                                                          const ImageView& frame,
                                                          std::string_view salt,
                                                          double min_score) {
    AccountUidDetection out{};
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty() || salt.empty() || ctx.should_stop()) {
        return out;
    }
    const Rect roi = uid_ocr_roi(*ctx.mapper);
    if (roi.empty()) return out;

    const auto hits = ctx.ocr->recognize(frame, roi);
    std::vector<std::pair<int, std::string>> ordered;
    for (const auto& h : hits) {
        const std::string c = common::compact_ascii_ws(h.text);
        if (c.empty() || h.score < min_score) continue;
        ordered.emplace_back(h.box.x, c);
    }
    if (ordered.empty()) return out;

    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    std::vector<std::string> texts;
    texts.reserve(ordered.size());
    for (const auto& item : ordered) {
        texts.push_back(item.second);
    }

    const auto parsed = parse_uid_from_texts(texts);
    out.status = parsed.status;
    if (parsed.status != AccountUidStatus::Recognized) {
        return out;
    }
    out.account_hash = hash_uid_with_salt(parsed.uid, salt);
    out.recognized = (out.account_hash != "unrecognized");
    if (!out.recognized) {
        out.status = AccountUidStatus::MalformedOrTruncated;
    }
    return out;
}

void AccountUidReader::emit_account_metric(TaskContext& ctx, const AccountUidDetection& detection) {
    if (!ctx.log) return;
    // 无 UID 标签（例如图鉴/烹饪/弹窗子页面）时静默跳过，避免覆盖当前活跃账号
    if (detection.status == AccountUidStatus::NoLabel) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("account_uid"));
    obj.set("account_hash", detection.recognized ? detection.account_hash : std::string("unrecognized"));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void AccountUidReader::maybe_detect_for_execution(TaskContext& ctx,
                                                  const std::filesystem::path& result_dir) {
    try {
        if (const auto multi = common::get_runtime_env("PETIT_MULTI_ACCOUNT_STATS"); multi.has_value()) {
            const std::string_view v(*multi);
            if (v == "0" || v == "false" || v == "FALSE") return;
        }
        if (!ctx.frames || !ctx.ocr || !ctx.mapper || ctx.should_stop()) return;

        std::string exec_key = "default";
        if (!result_dir.empty()) {
            if (const auto active = read_active_task_context(result_dir);
                active.has_value() && !active->execution_id.empty()) {
                exec_key = active->execution_id;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_uid_exec_mu);
            if (g_resolved_exec_key == exec_key) return;
            if (g_last_nolabel_exec_key == exec_key &&
                (now - g_last_nolabel_at) < kNoLabelRetryCooldown) {
                return;
            }
        }

        const std::filesystem::path salt_path = resolve_salt_path();
        if (salt_path.empty()) {
            return;
        }

        std::string salt_err;
        const std::string salt = load_or_create_local_salt(salt_path, &salt_err);
        if (salt.empty()) {
            if (ctx.log) {
                ctx.emit_log("[WARN] account_uid: local salt unavailable (" +
                             (salt_err.empty() ? std::string("unknown") : salt_err) +
                             "), keeping default stats scope");
            }
            std::lock_guard<std::mutex> lock(g_uid_exec_mu);
            g_last_nolabel_exec_key = exec_key;
            g_last_nolabel_at = now;
            return;
        }

        const auto frame_res = ctx.frames->capture();
        if (!frame_res.ok() || frame_res.value.empty()) return;

        const auto det = detect_account_hash(ctx, frame_res.value.view(), salt);
        if (det.status == AccountUidStatus::NoLabel) {
            std::lock_guard<std::mutex> lock(g_uid_exec_mu);
            g_last_nolabel_exec_key = exec_key;
            g_last_nolabel_at = now;
            return;
        }

        emit_account_metric(ctx, det);
        {
            std::lock_guard<std::mutex> lock(g_uid_exec_mu);
            g_resolved_exec_key = exec_key;
        }
    } catch (...) {
        // 账号归属识别为非关键附加能力，任何异常不得影响主任务执行
    }
}

void AccountUidReader::reset_execution_cache_for_test() {
    std::lock_guard<std::mutex> lock(g_uid_exec_mu);
    g_resolved_exec_key.clear();
    g_last_nolabel_exec_key.clear();
    g_last_nolabel_at = std::chrono::steady_clock::time_point{};
}

} // namespace petit
