#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace petit::common {

// 单层目录配额与过期清理配置（零后台线程、同步按需执行）。
// 约束：max_files / max_total_bytes 为 0 表示不限制对应维度；max_age_sec <= 0 表示不按年龄淘汰；
// tmp_marker 为空表示不执行崩溃残留临时文件专项清理。
struct DirQuotaOptions {
    std::size_t max_files = 0;
    std::uint64_t max_total_bytes = 0;
    std::int64_t max_age_sec = 0;
    std::int64_t stale_tmp_max_age_sec = 0;
    std::string tmp_marker;
    std::vector<std::string> allowed_suffixes;
    std::vector<std::filesystem::path> protected_paths;
};

// 单次目录配额清理统计结果。
struct DirQuotaStats {
    std::size_t removed_files = 0;
    std::size_t removed_tmp_files = 0;
    std::uint64_t removed_bytes = 0;
    std::size_t remaining_files = 0;
    std::uint64_t remaining_bytes = 0;
    std::size_t errors = 0;
};

// 同步清理单层目录内的超龄/超配额文件与崩溃残留临时文件：
// - 永不删除 dir 本身，不递归任何子目录；
// - 严格跳过符号链接（symlink）及非普通文件（目录/FIFO/设备等）；
// - 全链路使用 std::error_code，绝不抛出文件系统异常；
// - 淘汰顺序严格按 (mtime ASC, filename ASC)，尊重 protected_paths 与大小写不敏感 allowed_suffixes。
[[nodiscard]] DirQuotaStats prune_directory_quota(const std::filesystem::path& dir,
                                                  const DirQuotaOptions& opts = {});

} // namespace petit::common
