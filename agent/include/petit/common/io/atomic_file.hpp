#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace petit::common {

// PR #1936：面向 UI/日志/报告的脱敏文件错误原因，严格剥离本机绝对路径与原始系统文本（禁用 strerror/ec.message）。
[[nodiscard]] std::string file_error_reason(int err);
[[nodiscard]] std::string file_error_reason_ec(const std::error_code& ec);
[[nodiscard]] std::string file_error_reason_win32(unsigned long win_err);

enum class AtomicWriteMode : std::uint8_t {
    Fast = 0, // 常规流写 + flush + 同目录原子替换（缓存/快照/检查点）
    Durable,  // 独占建临时文件 + FlushFileBuffers/fsync + 原子替换 + 父目录 fsync（盐值/关键状态）
};

// RAII 临时文件清理守卫：未 commit 前退出作用域自动删除残留 .tmp 文件。
struct TempFileGuard {
    std::filesystem::path path;
    bool committed = false;

    TempFileGuard() = default;
    explicit TempFileGuard(std::filesystem::path p) : path(std::move(p)) {}
    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;
    TempFileGuard(TempFileGuard&& other) noexcept
        : path(std::move(other.path)), committed(other.committed) {
        other.committed = true;
        other.path.clear();
    }
    TempFileGuard& operator=(TempFileGuard&& other) noexcept {
        if (this != &other) {
            cleanup();
            path = std::move(other.path);
            committed = other.committed;
            other.committed = true;
            other.path.clear();
        }
        return *this;
    }
    ~TempFileGuard() noexcept { cleanup(); }

    void commit() noexcept { committed = true; }

private:
    void cleanup() noexcept {
        if (!committed && !path.empty()) {
            std::error_code rm_ec;
            std::filesystem::remove(path, rm_ec);
        }
    }
};

// 生成同目录唯一临时文件路径（含进程 PID 与原子单调计数，避免多线程/多进程写盘冲突）。
[[nodiscard]] std::filesystem::path make_unique_temp_path(const std::filesystem::path& target_path);

// 将数据写入临时文件（Durable 模式下独占创建并执行 FlushFileBuffers/fsync）。
[[nodiscard]] bool write_temp_file(const std::filesystem::path& tmp_path,
                                   const void* data,
                                   std::size_t size,
                                   AtomicWriteMode mode = AtomicWriteMode::Fast,
                                   std::string* err_out = nullptr);

// 同目录原子替换文件：Windows 使用 MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)，
// POSIX 使用 rename，Durable 模式下尽力同步父目录项。
[[nodiscard]] bool atomic_replace_file(const std::filesystem::path& tmp_path,
                                       const std::filesystem::path& target_path,
                                       AtomicWriteMode mode = AtomicWriteMode::Fast,
                                       std::string* err_out = nullptr);

// L0 统一原子写盘入口：自动创建父目录（可选）、写唯一临时文件、失败自动清理并原子替换目标。
[[nodiscard]] bool write_file_atomic(const std::filesystem::path& target_path,
                                     const void* data,
                                     std::size_t size,
                                     AtomicWriteMode mode = AtomicWriteMode::Fast,
                                     std::string* err_out = nullptr,
                                     bool create_parent_dirs = true);

[[nodiscard]] inline bool write_file_atomic(const std::filesystem::path& target_path,
                                            std::string_view content,
                                            AtomicWriteMode mode = AtomicWriteMode::Fast,
                                            std::string* err_out = nullptr,
                                            bool create_parent_dirs = true) {
    return write_file_atomic(target_path, content.data(), content.size(), mode, err_out, create_parent_dirs);
}

[[nodiscard]] inline bool write_file_atomic(const std::filesystem::path& target_path,
                                            std::span<const std::uint8_t> bytes,
                                            AtomicWriteMode mode = AtomicWriteMode::Fast,
                                            std::string* err_out = nullptr,
                                            bool create_parent_dirs = true) {
    return write_file_atomic(target_path, bytes.data(), bytes.size(), mode, err_out, create_parent_dirs);
}

} // namespace petit::common
