#include "petit/common/io/atomic_file.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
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

namespace petit::common {

std::string file_error_reason(int err) {
    if (err == 0) {
        return "系统未提供错误码";
    }
#ifdef EDEADLK
    if (err == EDEADLK) {
        return "被别的程序占用，等了约 10 秒仍未释放";
    }
#endif
    if (err == EBUSY
#ifdef ETXTBSY
        || err == ETXTBSY
#endif
    ) {
        return "被别的程序占用";
    }
    if (err == ENOSPC
#ifdef EDQUOT
        || err == EDQUOT
#endif
    ) {
        return "磁盘空间不足";
    }
    if (err == EACCES || err == EPERM
#ifdef EROFS
        || err == EROFS
#endif
    ) {
        return "访问被拒绝";
    }
    if (err == ENOENT) {
        return "文件或目录不存在";
    }
    return "系统错误 " + std::to_string(err);
}

std::string file_error_reason_win32(unsigned long win_err) {
    if (win_err == 0ul) {
        return "系统未提供错误码";
    }
    // 32=ERROR_SHARING_VIOLATION, 33=ERROR_LOCK_VIOLATION
    if (win_err == 32ul || win_err == 33ul) {
        return "被别的程序占用";
    }
    // 39=ERROR_HANDLE_DISK_FULL, 112=ERROR_DISK_FULL
    if (win_err == 39ul || win_err == 112ul) {
        return "磁盘空间不足";
    }
    // 5=ERROR_ACCESS_DENIED, 19=ERROR_WRITE_PROTECT
    if (win_err == 5ul || win_err == 19ul) {
        return "访问被拒绝";
    }
    // 2=ERROR_FILE_NOT_FOUND, 3=ERROR_PATH_NOT_FOUND
    if (win_err == 2ul || win_err == 3ul) {
        return "文件或目录不存在";
    }
    return "系统错误 " + std::to_string(win_err);
}

std::string file_error_reason_ec(const std::error_code& ec) {
    if (!ec) {
        return "系统未提供错误码";
    }
#ifdef _WIN32
    if (ec.category() == std::system_category()) {
        return file_error_reason_win32(static_cast<unsigned long>(ec.value()));
    }
#endif
    return file_error_reason(ec.value());
}

namespace {

std::atomic<std::uint64_t> g_atomic_tmp_seq{1u};

unsigned long current_process_id() noexcept {
#ifdef _WIN32
    return static_cast<unsigned long>(::_getpid());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

void set_err(std::string* err_out, std::string msg) {
    if (err_out != nullptr) {
        *err_out = std::move(msg);
    }
}

bool write_temp_fast(const std::filesystem::path& tmp_path,
                     const void* data,
                     std::size_t size,
                     std::string* err_out) {
    errno = 0;
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        set_err(err_out, "无法创建临时文件：" + file_error_reason(errno));
        return false;
    }
    if (size > 0) {
        errno = 0;
        ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!ofs.good()) {
            const int write_err = errno;
            set_err(err_out, "写入临时文件失败：" + file_error_reason(write_err));
            return false;
        }
    }
    errno = 0;
    ofs.flush();
    if (!ofs.good()) {
        const int flush_err = errno;
        set_err(err_out, "写入临时文件失败：" + file_error_reason(flush_err));
        return false;
    }
    errno = 0;
    ofs.close();
    if (ofs.fail()) {
        set_err(err_out, "关闭临时文件失败：" + file_error_reason(errno));
        return false;
    }
    return true;
}

bool write_temp_durable(const std::filesystem::path& tmp_path,
                        const void* data,
                        std::size_t size,
                        std::string* err_out,
                        bool* out_already_exists = nullptr) {
    if (out_already_exists != nullptr) {
        *out_already_exists = false;
    }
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
        const DWORD last_err = ::GetLastError();
        if (out_already_exists != nullptr && last_err == ERROR_FILE_EXISTS) {
            *out_already_exists = true;
        }
        set_err(err_out, "创建临时文件失败：" + file_error_reason_win32(last_err));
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

    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - offset, 0x40000000u));
        DWORD written = 0;
        if (!::WriteFile(handle, bytes + offset, chunk, &written, nullptr) || written == 0) {
            set_err(err_out, "写入临时文件失败：" + file_error_reason_win32(::GetLastError()));
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (!::FlushFileBuffers(handle)) {
        set_err(err_out, "刷盘临时文件失败：" + file_error_reason_win32(::GetLastError()));
        return false;
    }
    const BOOL closed = ::CloseHandle(handle);
    closer.h = INVALID_HANDLE_VALUE;
    if (closed == 0) {
        set_err(err_out, "关闭临时文件失败：" + file_error_reason_win32(::GetLastError()));
        return false;
    }
    return true;
#else
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int open_errno = errno;
        if (out_already_exists != nullptr && open_errno == EEXIST) {
            *out_already_exists = true;
        }
        set_err(err_out, "创建临时文件失败：" + file_error_reason(open_errno));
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

    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = ::write(fd, bytes + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            set_err(err_out, "写入临时文件失败：" + file_error_reason(errno));
            return false;
        }
        if (n == 0) {
            set_err(err_out, "写入临时文件未推进（返回 0 字节）");
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    while (::fsync(fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        set_err(err_out, "刷盘临时文件失败：" + file_error_reason(errno));
        return false;
    }
    const int rc = ::close(fd);
    closer.f = -1;
    if (rc != 0) {
        set_err(err_out, "关闭临时文件失败：" + file_error_reason(errno));
        return false;
    }
    return true;
#endif
}

} // namespace

std::filesystem::path make_unique_temp_path(const std::filesystem::path& target_path) {
    if (target_path.empty()) {
        return {};
    }
    const std::uint64_t seq = g_atomic_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    const auto ns_ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    std::filesystem::path tmp = target_path;
    tmp += ".tmp." + std::to_string(current_process_id()) + "." + std::to_string(ns_ticks) + "." +
           std::to_string(seq);
    return tmp;
}

bool write_temp_file(const std::filesystem::path& tmp_path,
                     const void* data,
                     std::size_t size,
                     AtomicWriteMode mode,
                     std::string* err_out) {
    if (err_out != nullptr) {
        err_out->clear();
    }
    if (tmp_path.empty()) {
        set_err(err_out, "临时文件路径为空");
        return false;
    }
    if (size > 0 && data == nullptr) {
        set_err(err_out, "写入数据为空但长度非零");
        return false;
    }
    if (mode == AtomicWriteMode::Durable) {
        return write_temp_durable(tmp_path, data, size, err_out);
    }
    return write_temp_fast(tmp_path, data, size, err_out);
}

bool atomic_replace_file(const std::filesystem::path& tmp_path,
                         const std::filesystem::path& target_path,
                         AtomicWriteMode mode,
                         std::string* err_out) {
    if (err_out != nullptr) {
        err_out->clear();
    }
    if (tmp_path.empty() || target_path.empty()) {
        set_err(err_out, "原子替换文件路径为空");
        return false;
    }
#ifdef _WIN32
    (void)mode;
    // Windows 下 std::filesystem::rename 在部分 MinGW 运行时不会覆盖已有目标，
    // 统一使用 MoveFileExW 保证同目录原子替换与落盘直写。
    const std::wstring wtmp = tmp_path.wstring();
    const std::wstring wdst = target_path.wstring();
    if (::MoveFileExW(wtmp.c_str(), wdst.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        set_err(err_out, "原子替换目标文件失败：" + file_error_reason_win32(::GetLastError()));
        return false;
    }
    return true;
#else
    std::error_code ec;
    std::filesystem::rename(tmp_path, target_path, ec);
    if (ec) {
        set_err(err_out, "原子替换目标文件失败：" + file_error_reason_ec(ec));
        return false;
    }
#ifdef O_DIRECTORY
    if (mode == AtomicWriteMode::Durable) {
        // 尽力同步父目录项（相对单文件名回退 "."），降低异常断电时新目录项丢失风险。
        const std::filesystem::path dir_path =
            target_path.has_parent_path() ? target_path.parent_path() : std::filesystem::path(".");
        const int dir_fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir_fd >= 0) {
            while (::fsync(dir_fd) != 0 && errno == EINTR) {}
            ::close(dir_fd);
        }
    }
#else
    (void)mode;
#endif
    return true;
#endif
}

bool write_file_atomic(const std::filesystem::path& target_path,
                       const void* data,
                       std::size_t size,
                       AtomicWriteMode mode,
                       std::string* err_out,
                       bool create_parent_dirs) {
    if (err_out != nullptr) {
        err_out->clear();
    }
    if (target_path.empty()) {
        set_err(err_out, "目标文件路径为空");
        return false;
    }
    if (size > 0 && data == nullptr) {
        set_err(err_out, "写入数据为空但长度非零");
        return false;
    }
    if (create_parent_dirs && target_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(target_path.parent_path(), ec);
        if (ec) {
            set_err(err_out, "创建父目录失败：" + file_error_reason_ec(ec));
            return false;
        }
    }

    // Durable 模式使用独占建文件（CREATE_NEW / O_EXCL）；若遇极端同名碰撞（如 PID 复用残留）有限重试 3 次。
    constexpr int kMaxCreateAttempts = 4;
    for (int attempt = 0; attempt < kMaxCreateAttempts; ++attempt) {
        TempFileGuard guard(make_unique_temp_path(target_path));
        if (mode == AtomicWriteMode::Durable) {
            bool already_exists = false;
            if (!write_temp_durable(guard.path, data, size, err_out, &already_exists)) {
                if (already_exists && attempt + 1 < kMaxCreateAttempts) {
                    // 文件原本已存在，避免析构误删他人文件。
                    guard.commit();
                    continue;
                }
                return false;
            }
        } else {
            if (!write_temp_fast(guard.path, data, size, err_out)) {
                return false;
            }
        }
        if (!atomic_replace_file(guard.path, target_path, mode, err_out)) {
            return false;
        }
        guard.commit();
        return true;
    }
    return false;
}

} // namespace petit::common
