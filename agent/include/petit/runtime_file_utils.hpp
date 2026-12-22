#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace petit::common {

// 分块有界读取文件，避免 file_size + rdbuf TOCTOU 竞态与超大文件 OOM。
// 任意失败路径（空路径、非普通文件、打开失败、超过 max_bytes 或流错误）均清空 out 并返回 false。
[[nodiscard]] inline bool read_bounded_file(const std::filesystem::path& path,
                                            std::size_t max_bytes,
                                            std::string& out) {
    out.clear();
    if (path.empty()) {
        return false;
    }
    // 先校验普通文件，规避 Linux/Android NDK libc++ 下打开目录误返回空串的风险。
    std::error_code ec_reg;
    if (!std::filesystem::is_regular_file(path, ec_reg) || ec_reg) {
        return false;
    }
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    out.reserve(std::min<std::size_t>(max_bytes, 4096u));
    std::array<char, 4096u> chunk{};
    while (ifs.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || ifs.gcount() > 0) {
        const auto got = static_cast<std::size_t>(ifs.gcount());
        // 使用减法判断上限，规避 out.size() + got 潜在无符号溢出。
        if (got > max_bytes - out.size()) {
            out.clear();
            return false;
        }
        out.append(chunk.data(), got);
        if (ifs.eof()) {
            break;
        }
    }
    if (ifs.bad() || (ifs.fail() && !ifs.eof())) {
        out.clear();
        return false;
    }
    return true;
}

// 生成单文件元数据指纹（长度前缀规范路径 + 字节数 + 修改时间戳），
// 长度前缀可避免路径含分隔符（'|'/'#'/'@'）时与多文件拼接串发生碰撞；
// stat 失败时使用 '?' 占位，避免与真实的 0 字节 / epoch-0 文件碰撞。
[[nodiscard]] inline std::string file_fingerprint_token(const std::filesystem::path& path) {
    if (path.empty()) {
        return "-";
    }
    std::error_code ec_sz;
    const auto sz = std::filesystem::file_size(path, ec_sz);
    std::error_code ec_mt;
    const auto mt = std::filesystem::last_write_time(path, ec_mt);
    const std::string pstr = path.generic_string();
    std::string out;
    out.reserve(pstr.size() + 48u);
    out += std::to_string(pstr.size());
    out.push_back(':');
    out += pstr;
    out.push_back('#');
    if (ec_sz) {
        out.push_back('?');
    } else {
        out += std::to_string(static_cast<unsigned long long>(sz));
    }
    out.push_back('@');
    if (ec_mt) {
        out.push_back('?');
    } else {
        out += std::to_string(static_cast<long long>(mt.time_since_epoch().count()));
    }
    return out;
}

[[nodiscard]] inline std::string file_fingerprint_token(const std::optional<std::filesystem::path>& path) {
    return (path.has_value() && !path->empty()) ? file_fingerprint_token(*path) : std::string("-");
}

// 线程安全的单槽指纹缓存：仅在读/写槽位时持锁，loader() 在锁外执行以避免 I/O 阻塞并发读；
// 通过 generation_ 代次防止慢线程旧结果覆盖新指纹或复活已被 reset() 清空的条目。
template <typename T>
class FingerprintCache {
public:
    FingerprintCache() = default;
    FingerprintCache(const FingerprintCache&) = delete;
    FingerprintCache& operator=(const FingerprintCache&) = delete;

    template <typename LoaderFn>
    [[nodiscard]] std::shared_ptr<const T> get_or_load(std::string_view fingerprint, LoaderFn&& loader) {
        std::uint64_t observed_gen = 0;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (value_ != nullptr && fingerprint_ == fingerprint) {
                return value_;
            }
            observed_gen = generation_;
        }
        std::shared_ptr<const T> loaded = std::forward<LoaderFn>(loader)();
        if (loaded != nullptr) {
            std::string fp_copy(fingerprint);
            std::lock_guard<std::mutex> lk(mutex_);
            if (generation_ == observed_gen) {
                fingerprint_ = std::move(fp_copy);
                value_ = loaded;
                ++generation_;
            }
        }
        return loaded;
    }

    void reset() {
        std::lock_guard<std::mutex> lk(mutex_);
        fingerprint_.clear();
        value_.reset();
        ++generation_;
    }

private:
    std::mutex mutex_;
    std::uint64_t generation_ = 0;
    std::string fingerprint_;
    std::shared_ptr<const T> value_;
};

namespace detail {

// 静态槽位仅按 (T, Tag) 参数化，避免不同调用点 lambda 类型（LoaderFn）触发重复实例化。
template <typename T, typename Tag>
[[nodiscard]] inline FingerprintCache<T>& fingerprint_cache_slot() {
    static FingerprintCache<T> cache;
    return cache;
}

} // namespace detail

// 按 (T, Tag) 唯一定位的进程级指纹缓存便捷入口。
template <typename T, typename Tag, typename LoaderFn>
[[nodiscard]] std::shared_ptr<const T> cached_by_fingerprint(std::string_view fingerprint, LoaderFn&& loader) {
    return detail::fingerprint_cache_slot<T, Tag>().get_or_load(fingerprint, std::forward<LoaderFn>(loader));
}

} // namespace petit::common
