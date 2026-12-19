#include "petit/account_uid_reader.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <random>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

namespace {

inline std::uint32_t rotr32(std::uint32_t x, std::uint32_t n) noexcept {
    return (x >> n) | (x << (32u - n));
}

std::string compact_ws(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') out.push_back(c);
    }
    return out;
}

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
std::atomic<std::uint64_t> g_salt_tmp_seq{0};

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

unsigned long current_process_id() noexcept {
#ifdef _WIN32
    return static_cast<unsigned long>(::_getpid());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

struct TempFileGuard {
    std::filesystem::path path;
    bool committed = false;

    ~TempFileGuard() noexcept {
        if (!committed && !path.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(path, rm_ec);
        }
    }
};

[[nodiscard]] bool write_and_sync_temp_file(const std::filesystem::path& tmp_path,
                                            std::string_view content) noexcept {
#ifdef _WIN32
    const std::wstring wtmp = tmp_path.wstring();
    HANDLE handle = ::CreateFileW(wtmp.c_str(),
                                  GENERIC_WRITE,
                                  0,
                                  nullptr,
                                  CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    struct HandleCloser {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~HandleCloser() noexcept {
            if (h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(h);
            }
        }
    } closer{handle};

    std::size_t offset = 0;
    while (offset < content.size()) {
        const DWORD chunk = static_cast<DWORD>(content.size() - offset);
        DWORD written = 0;
        if (!::WriteFile(handle, content.data() + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (!::FlushFileBuffers(handle)) {
        return false;
    }
    const BOOL closed = ::CloseHandle(handle);
    closer.h = INVALID_HANDLE_VALUE;
    return closed != 0;
#else
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    struct FdCloser {
        int f = -1;
        ~FdCloser() noexcept {
            if (f >= 0) {
                ::close(f);
            }
        }
    } closer{fd};

    std::size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t n = ::write(fd, content.data() + offset, content.size() - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
    const int rc = ::close(fd);
    closer.f = -1;
    return rc == 0;
#endif
}

[[nodiscard]] bool atomic_replace_file(const std::filesystem::path& tmp_path,
                                       const std::filesystem::path& target_path) noexcept {
#ifdef _WIN32
    // Windows 下 std::filesystem::rename 在部分 MinGW 运行时不会覆盖既有目标，
    // 使用 MoveFileExW 保证同目录原子替换与落盘直写。
    const std::wstring wtmp = tmp_path.wstring();
    const std::wstring wdst = target_path.wstring();
    return ::MoveFileExW(wtmp.c_str(), wdst.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    std::error_code ec;
    std::filesystem::rename(tmp_path, target_path, ec);
    if (ec) {
        return false;
    }
#ifdef O_DIRECTORY
    // 尽力同步父目录项（相对单文件名回退 "."），降低 Android/Linux 异常断电时新文件名丢失风险。
    const std::filesystem::path dir_path =
        target_path.has_parent_path() ? target_path.parent_path() : std::filesystem::path(".");
    const int dir_fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd >= 0) {
        (void)::fsync(dir_fd);
        ::close(dir_fd);
    }
#endif
    return true;
#endif
}

void set_salt_error(std::string* error_out, std::string msg) {
    if (error_out != nullptr) {
        *error_out = std::move(msg);
    }
}

[[nodiscard]] bool atomic_write_salt_target(const std::filesystem::path& target_path,
                                            std::string_view content,
                                            std::string* error_out) {
    const std::uint64_t seq = g_salt_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path tmp_path = target_path;
    tmp_path += ".tmp." + std::to_string(current_process_id()) + "." + std::to_string(seq);
    TempFileGuard tmp_guard{tmp_path, false};

    if (!write_and_sync_temp_file(tmp_path, content)) {
        set_salt_error(error_out, "account_salt_temp_write_failed");
        return false;
    }
    if (!atomic_replace_file(tmp_path, target_path)) {
        set_salt_error(error_out, "account_salt_atomic_replace_failed");
        return false;
    }
    tmp_guard.committed = true;
    return true;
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
        const std::string c = compact_ws(t);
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
    static constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    std::array<std::uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    std::vector<std::uint8_t> msg(input.begin(), input.end());
    const std::uint64_t bit_len = static_cast<std::uint64_t>(msg.size()) * 8ull;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) {
        msg.push_back(0x00u);
    }
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu));
    }

    for (std::size_t chunk = 0; chunk < msg.size(); chunk += 64u) {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16u; ++i) {
            const std::size_t j = chunk + i * 4u;
            w[i] = (static_cast<std::uint32_t>(msg[j]) << 24) |
                   (static_cast<std::uint32_t>(msg[j + 1]) << 16) |
                   (static_cast<std::uint32_t>(msg[j + 2]) << 8) |
                   (static_cast<std::uint32_t>(msg[j + 3]));
        }
        for (std::size_t i = 16u; i < 64u; ++i) {
            const std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

        for (std::size_t i = 0; i < 64u; ++i) {
            const std::uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = hh + S1 + ch + kK[i] + w[i];
            const std::uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;

            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (std::uint32_t word : h) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(word >> shift) & 0xFu]);
        }
    }
    return hex;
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
    const std::uint64_t seq = g_salt_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    std::filesystem::path tmp_path = salt_file;
    tmp_path += ".tmp." + std::to_string(current_process_id()) + "." + std::to_string(seq);
    TempFileGuard tmp_guard{tmp_path, false};

    if (!write_and_sync_temp_file(tmp_path, salt)) {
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

    if (!atomic_replace_file(tmp_path, salt_file)) {
        if (const auto raced = read_valid_salt_file(salt_file); raced.has_value()) {
            return *raced;
        }
        set_salt_error(error_out, "account_salt_atomic_replace_failed");
        return {};
    }
    tmp_guard.committed = true;

    // 首次新建主盐时同步原子写入 .bak（与 Kotlin AtomicFileStore 契约对齐），避免由 C++ 率先建盐的设备终身缺备份。
    if (!recovered_from_bak.has_value() && !read_valid_salt_file(bak_path).has_value()) {
        std::string ignored_bak_err;
        (void)atomic_write_salt_target(bak_path, salt, &ignored_bak_err);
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
        const std::string c = compact_ws(h.text);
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
        if (const char* multi = std::getenv("PETIT_MULTI_ACCOUNT_STATS")) {
            const std::string_view v(multi);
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

        std::filesystem::path salt_path;
        if (const char* env_salt = std::getenv("PETIT_ACCOUNT_SALT_FILE");
            env_salt && env_salt[0] != '\0') {
            salt_path = std::filesystem::path(env_salt);
        } else if (const char* user_dir = std::getenv("PI_USER_DATA_DIR");
                   user_dir && user_dir[0] != '\0') {
            salt_path = std::filesystem::path(user_dir) / "account_salt.bin";
        } else {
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
