#include "petit/common/io/dir_quota.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <string_view>
#include <system_error>
#include <utility>

namespace petit::common {

namespace {

namespace fs = std::filesystem;

std::string path_filename_utf8(const fs::path& p) {
    const auto u8 = p.filename().u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

unsigned char ascii_lower(unsigned char c) noexcept {
    return static_cast<unsigned char>(std::tolower(c));
}

bool ends_with_ascii_icase(std::string_view text, std::string_view suffix) noexcept {
    if (suffix.empty() || text.size() < suffix.size()) {
        return false;
    }
    const std::size_t off = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (ascii_lower(static_cast<unsigned char>(text[off + i])) !=
            ascii_lower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool filename_matches_platform(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
#ifdef _WIN32
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(static_cast<unsigned char>(a[i])) !=
            ascii_lower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
#else
    return a == b;
#endif
}

bool matches_allowed_suffixes(std::string_view filename,
                              const std::vector<std::string>& allowed_suffixes) noexcept {
    if (allowed_suffixes.empty()) {
        return true;
    }
    for (const std::string& suffix : allowed_suffixes) {
        if (!suffix.empty() && ends_with_ascii_icase(filename, suffix)) {
            return true;
        }
    }
    return false;
}

struct ProtectedMatcher {
    fs::path raw_path;
    fs::path lex_norm;
    std::string filename;
    bool filename_only = false;
    bool same_parent_as_dir = false;
};

std::vector<ProtectedMatcher> build_protected_matchers(const fs::path& dir,
                                                       const std::vector<fs::path>& protected_paths) {
    std::vector<ProtectedMatcher> matchers;
    if (protected_paths.empty()) {
        return matchers;
    }

    const fs::path dir_norm = dir.lexically_normal();
    std::error_code dir_canon_ec;
    const fs::path dir_canon = fs::weakly_canonical(dir, dir_canon_ec);

    matchers.reserve(protected_paths.size());
    for (const fs::path& prot : protected_paths) {
        if (prot.empty()) {
            continue;
        }
        ProtectedMatcher m{};
        m.raw_path = prot;
        m.lex_norm = prot.lexically_normal();
        m.filename = path_filename_utf8(prot);
        m.filename_only = !prot.has_parent_path();
        if (!m.filename_only) {
            const fs::path parent = prot.parent_path();
            if (parent.lexically_normal() == dir_norm) {
                m.same_parent_as_dir = true;
            } else {
                std::error_code eq_ec;
                if (fs::equivalent(parent, dir, eq_ec) && !eq_ec) {
                    m.same_parent_as_dir = true;
                } else if (!dir_canon_ec) {
                    std::error_code p_canon_ec;
                    const fs::path parent_canon = fs::weakly_canonical(parent, p_canon_ec);
                    if (!p_canon_ec && parent_canon == dir_canon) {
                        m.same_parent_as_dir = true;
                    }
                }
            }
        }
        matchers.push_back(std::move(m));
    }
    return matchers;
}

bool is_path_protected(const fs::path& candidate,
                       std::string_view filename,
                       const std::vector<ProtectedMatcher>& matchers) {
    if (matchers.empty()) {
        return false;
    }
    const fs::path cand_norm = candidate.lexically_normal();
    for (const ProtectedMatcher& m : matchers) {
        if (cand_norm == m.lex_norm) {
            return true;
        }
        if (!m.filename.empty() && (m.filename_only || m.same_parent_as_dir) &&
            filename_matches_platform(filename, m.filename)) {
            return true;
        }
        if (!m.filename_only) {
            std::error_code eq_ec;
            if (fs::equivalent(candidate, m.raw_path, eq_ec) && !eq_ec) {
                return true;
            }
        }
    }
    return false;
}

struct QuotaEntry {
    fs::path path;
    std::string filename;
    std::uint64_t size_bytes = 0;
    fs::file_time_type mtime{};
    bool is_protected = false;
    bool removed = false;
};

} // namespace

DirQuotaStats prune_directory_quota(const fs::path& dir, const DirQuotaOptions& opts) {
    DirQuotaStats stats{};
    if (dir.empty()) {
        return stats;
    }

    std::error_code ec;
    // 使用 symlink_status 同时防顶层符号链接目录，并精确区分 ENOENT（目录不存在不记错）与真实 IO/权限错误。
    const fs::file_status dir_st = fs::symlink_status(dir, ec);
    if (ec) {
        if (ec != std::errc::no_such_file_or_directory) {
            ++stats.errors;
        }
        return stats;
    }
    if (!fs::is_directory(dir_st)) {
        return stats;
    }

    const auto matchers = build_protected_matchers(dir, opts.protected_paths);
    const auto now_file_time = fs::file_time_type::clock::now();
    const auto stale_tmp_age =
        std::chrono::seconds(std::max<std::int64_t>(0, opts.stale_tmp_max_age_sec));

    std::vector<QuotaEntry> entries;
    std::uint64_t total_bytes = 0;

    // 显式使用 it.increment(ec) 而非 range-for，确保整个目录遍历链路零 filesystem_error 抛出。
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        ++stats.errors;
        return stats;
    }
    const fs::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code item_ec;
        // 使用 symlink_status 而非 is_regular_file(status)，避免跟随符号链接误删目标文件。
        const fs::file_status st = it->symlink_status(item_ec);
        if (item_ec) {
            ++stats.errors;
            continue;
        }
        if (fs::is_symlink(st) || !fs::is_regular_file(st)) {
            continue;
        }

        const fs::path p = it->path();
        const std::string fname = path_filename_utf8(p);

        if (!opts.tmp_marker.empty() && fname.find(opts.tmp_marker) != std::string::npos) {
            if (!is_path_protected(p, fname, matchers)) {
                const auto mtime = it->last_write_time(item_ec);
                if (item_ec) {
                    ++stats.errors;
                } else {
                    const bool is_stale =
                        (stale_tmp_age.count() == 0) ||
                        (mtime <= now_file_time && (now_file_time - mtime) >= stale_tmp_age);
                    if (is_stale) {
                        std::error_code rm_ec;
                        const bool removed = fs::remove(p, rm_ec);
                        if (rm_ec) {
                            ++stats.errors;
                        } else if (removed) {
                            ++stats.removed_tmp_files;
                        }
                    }
                }
            }
            continue;
        }

        if (!matches_allowed_suffixes(fname, opts.allowed_suffixes)) {
            continue;
        }

        const auto fsize = static_cast<std::uint64_t>(it->file_size(item_ec));
        if (item_ec) {
            ++stats.errors;
            continue;
        }
        const auto mtime = it->last_write_time(item_ec);
        if (item_ec) {
            ++stats.errors;
            continue;
        }

        const bool is_prot = is_path_protected(p, fname, matchers);
        total_bytes += fsize;
        entries.push_back(QuotaEntry{p, fname, fsize, mtime, is_prot, false});
    }
    if (ec) {
        ++stats.errors;
    }

    stats.remaining_files = entries.size();
    stats.remaining_bytes = total_bytes;

    const bool check_age = opts.max_age_sec > 0;
    const bool over_files = (opts.max_files > 0u) && (stats.remaining_files > opts.max_files);
    const bool over_bytes =
        (opts.max_total_bytes > 0u) && (stats.remaining_bytes > opts.max_total_bytes);
    if (!check_age && !over_files && !over_bytes) {
        return stats;
    }

    std::sort(entries.begin(), entries.end(), [](const QuotaEntry& a, const QuotaEntry& b) {
        if (a.mtime != b.mtime) {
            return a.mtime < b.mtime;
        }
        return a.filename < b.filename;
    });

    auto remove_entry = [&](QuotaEntry& entry) {
        std::error_code rm_ec;
        const bool removed = fs::remove(entry.path, rm_ec);
        if (rm_ec) {
            ++stats.errors;
            return;
        }
        if (removed) {
            entry.removed = true;
            ++stats.removed_files;
            stats.removed_bytes += entry.size_bytes;
            if (stats.remaining_files > 0u) {
                --stats.remaining_files;
            }
            stats.remaining_bytes = (stats.remaining_bytes >= entry.size_bytes)
                                        ? (stats.remaining_bytes - entry.size_bytes)
                                        : 0u;
        }
    };

    // 阶段 1：先按 max_age_sec 清理超龄非受保护文件。
    if (check_age) {
        const auto max_age = std::chrono::seconds(opts.max_age_sec);
        for (QuotaEntry& entry : entries) {
            if (entry.removed || entry.is_protected) {
                continue;
            }
            if (entry.mtime <= now_file_time && (now_file_time - entry.mtime) >= max_age) {
                remove_entry(entry);
            }
        }
    }

    // 阶段 2：再按 (mtime ASC, filename ASC) 逐个淘汰直至满足 max_files 与 max_total_bytes。
    for (QuotaEntry& entry : entries) {
        const bool still_over_files =
            (opts.max_files > 0u) && (stats.remaining_files > opts.max_files);
        const bool still_over_bytes =
            (opts.max_total_bytes > 0u) && (stats.remaining_bytes > opts.max_total_bytes);
        if (!still_over_files && !still_over_bytes) {
            break;
        }
        if (entry.removed || entry.is_protected) {
            continue;
        }
        remove_entry(entry);
    }

    return stats;
}

} // namespace petit::common
