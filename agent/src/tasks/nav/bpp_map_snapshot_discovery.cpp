// BPP 缓存快照发现与账号归属：候选目录枚举、UID 筛选与时间排序、SDK XML 账号解析、
// 共享/提权单文件复制、快照清单读写与单调同步序号管理。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"

#if defined(__ANDROID__)
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/sha256.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;
using namespace detail;

std::atomic<std::uint64_t> g_snap_sync_seq{1};

std::vector<CacheSnapshot> enumerate_valid_sets_impl(
    const fs::path& root,
    const MapKey& key,
    std::span<const std::string_view> required_layers,
    std::vector<std::string>& rejected,
    std::string_view only_uid = {}) {
    std::vector<CacheSnapshot> out;
    const fs::path nav_root = root / "Navmesh";
    const fs::path btid_root = root / "BlockTerrainInfo";
    std::error_code ec;
    const std::string prefix = key.prefix();
    std::set<std::string> found_canonical_uids;

    auto collect_uid_set = [&](const std::string& uid,
                               const fs::path& nav_dir,
                               const fs::path& layer_dir) -> bool {
        std::error_code loc_ec;
        if (!fs::is_directory(layer_dir, loc_ec)) {
            rejected.push_back("Uid_" + uid + ": BlockTerrainInfo/Uid 目录缺失");
            return false;
        }
        LayerPathMap layers;
        std::vector<std::string> all_missing;
        std::vector<std::string> required_missing;
        for (const auto layer : kRequiredLayers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            const bool exists = fs::is_regular_file(p, loc_ec);
            if (exists) layers.emplace(std::string(layer), p);
            else all_missing.emplace_back(layer);
        }
        for (const auto layer : required_layers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            if (!fs::is_regular_file(p, loc_ec)) required_missing.emplace_back(layer);
        }
        if (!required_missing.empty()) {
            std::string msg = "Uid_" + uid + ": missing=";
            for (std::size_t i = 0; i < required_missing.size(); ++i) {
                if (i != 0) msg += ",";
                msg += required_missing[i];
            }
            rejected.push_back(std::move(msg));
            return false;
        }
        std::vector<fs::path> nav_files;
        loc_ec.clear();
        for (const auto& f : fs::directory_iterator(nav_dir, loc_ec)) {
            if (loc_ec) break;
            std::error_code f_ec;
            if (!f.is_regular_file(f_ec)) continue;
            if (navmesh_name_matches(f.path().filename().string(), prefix)) {
                nav_files.push_back(f.path());
            }
        }
        if (nav_files.empty()) {
            rejected.push_back("Uid_" + uid + ": navmesh_" + prefix + "_*.nav 缺失");
            return false;
        }
        for (const auto& nav : nav_files) {
            CacheSnapshot snap{};
            snap.root = root;
            snap.source_root = root;
            snap.uid = uid;
            snap.navmesh_path = nav;
            snap.source_navmesh_path = nav;
            snap.layer_paths = layers;
            snap.missing_layers = all_missing;
            out.push_back(std::move(snap));
        }
        return true;
    };

    // 规范布局：<root>/Navmesh/Uid_<uid>/ + <root>/BlockTerrainInfo/Uid_<uid>/
    if (fs::is_directory(nav_root, ec) && fs::is_directory(btid_root, ec)) {
        ec.clear();
        for (const auto& entry : fs::directory_iterator(nav_root, ec)) {
            if (ec) break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(entry.path().filename().string(), uid)) continue;
            if (!only_uid.empty() && uid != only_uid) continue;
            if (collect_uid_set(uid, entry.path(), btid_root / ("Uid_" + uid))) {
                found_canonical_uids.insert(uid);
            }
        }
    }

    // 兼容历史同步布局：<root>/Uid_<uid>/Navmesh/ + <root>/Uid_<uid>/BlockTerrainInfo/；
    // 若规范布局已为同一 UID 产出有效快照，则优先保留规范布局避免重复或回退旧副本。
    ec.clear();
    if (fs::is_directory(root, ec)) {
        ec.clear();
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (ec) break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(entry.path().filename().string(), uid)) continue;
            if (!only_uid.empty() && uid != only_uid) continue;
            if (found_canonical_uids.find(uid) != found_canonical_uids.end()) continue;
            const fs::path sub_nav = entry.path() / "Navmesh";
            if (!fs::is_directory(sub_nav, entry_ec)) continue;
            (void)collect_uid_set(uid, sub_nav, entry.path() / "BlockTerrainInfo");
        }
    }
    return out;
}

std::uint64_t snapshot_max_mtime_ticks(const CacheSnapshot& snap) {
    std::uint64_t best = file_mtime_ticks(snap.navmesh_path);
    for (const auto& [layer, p] : snap.layer_paths) {
        (void)layer;
        best = std::max(best, file_mtime_ticks(p));
    }
    return best;
}

std::string sanitize_digits_uid(std::string_view raw) {
    std::string out;
    for (const char ch : raw) {
        if (ch >= '0' && ch <= '9') {
            out.push_back(ch);
        } else if (!out.empty()) {
            break;
        }
    }
    return (out.size() >= 5u && out.size() <= 16u) ? out : std::string{};
}

Result<bool> copy_file_shared(const fs::path& src, const fs::path& dst) {
    errno = 0;
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) {
        const int err = errno;
        return Result<bool>::failure("无法读取源缓存文件：" + petit::common::file_error_reason(err));
    }
    std::error_code ec;
    if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
    errno = 0;
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        const int err = errno;
        return Result<bool>::failure("无法创建快照文件：" + petit::common::file_error_reason(err));
    }
    std::array<char, 64 * 1024> buf{};
    while (in.good()) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got > 0) out.write(buf.data(), got);
    }
    if (!in.eof() || !out.good()) {
        const int err = errno;
        return Result<bool>::failure("拷贝缓存文件失败：" + petit::common::file_error_reason(err));
    }
    // 快照仅对本应用所有者可读写（0600），绝不放宽为全局可读。
    fs::permissions(dst,
                    fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    return Result<bool>::success(true);
}

bool is_lower_hex_64(std::string_view s) noexcept {
    if (s.size() != 64u) return false;
    for (const char ch : s) {
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!ok) return false;
    }
    return true;
}

bool constant_time_eq_64(std::string_view a, std::string_view b) noexcept {
    if (a.size() != 64u || b.size() != 64u) return false;
    unsigned char diff = 0u;
    for (std::size_t i = 0; i < 64u; ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

std::string generate_random_uid_salt_hex() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string salt;
    salt.reserve(64u);
    for (int i = 0; i < 32; ++i) {
        const auto byte = static_cast<std::uint8_t>(rd() & 0xFFu);
        salt.push_back(kHex[(byte >> 4) & 0x0Fu]);
        salt.push_back(kHex[byte & 0x0Fu]);
    }
    return salt;
}

void collect_candidate_uids_under(const fs::path& root, std::set<std::string>& out_uids) {
    if (root.empty()) return;
    std::error_code ec;
    if (!fs::is_directory(root, ec) || ec) return;

    auto scan_uid_subdirs = [&](const fs::path& parent) {
        std::error_code dir_ec;
        if (!fs::is_directory(parent, dir_ec) || dir_ec) return;
        for (const auto& entry : fs::directory_iterator(parent, dir_ec)) {
            if (dir_ec) break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) continue;
            std::string uid;
            if (is_uid_dir_name(entry.path().filename().string(), uid)) {
                out_uids.insert(std::move(uid));
            }
        }
    };

    scan_uid_subdirs(root / "Navmesh");
    scan_uid_subdirs(root / "BlockTerrainInfo");
    scan_uid_subdirs(root);

    ec.clear();
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        if (ec) break;
        std::error_code f_ec;
        if (!entry.is_regular_file(f_ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("manifest_", 0) != 0 || name.size() <= 14u ||
            name.substr(name.size() - 4u) != ".txt") {
            continue;
        }
        const std::size_t marker = name.rfind("_Uid_");
        if (marker == std::string::npos) continue;
        const std::string uid = sanitize_digits_uid(
            std::string_view(name).substr(marker + 5u, name.size() - (marker + 5u) - 4u));
        if (!uid.empty()) {
            out_uids.insert(uid);
        }
    }
}

std::string resolve_uid_from_salted_hash_file(const fs::path& snapshot_root,
                                              const fs::path& game_path) {
    if (snapshot_root.empty()) return {};
    const fs::path hash_path = snapshot_root / "active_uid_hash.txt";
    std::error_code ec;
    if (!fs::is_regular_file(hash_path, ec) || ec) return {};
    auto bytes = read_file_bytes(hash_path);
    if (!bytes.ok() || bytes.value.empty() || bytes.value.size() > 512u) return {};
    std::string_view text(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size());
    text = petit::common::trim_ascii_view(text);
    constexpr std::string_view kPrefix = "salted_sha256_v1:";
    if (text.size() != kPrefix.size() + 64u + 1u + 64u ||
        text.rfind(kPrefix, 0) != 0 ||
        text[kPrefix.size() + 64u] != ':') {
        return {};
    }
    const std::string_view salt = text.substr(kPrefix.size(), 64u);
    const std::string_view expected_digest = text.substr(kPrefix.size() + 65u, 64u);
    if (!is_lower_hex_64(salt) || !is_lower_hex_64(expected_digest)) {
        return {};
    }

    std::set<std::string> candidates;
    collect_candidate_uids_under(snapshot_root, candidates);
    if (!game_path.empty()) {
        collect_candidate_uids_under(game_path, candidates);
    }
    for (const auto& cand : candidates) {
        const std::string actual = hash_active_account_uid(cand, salt);
        if (constant_time_eq_64(actual, expected_digest)) {
            return cand;
        }
    }
    return {};
}

} // namespace

namespace detail {

std::uint64_t next_snap_sync_seq() noexcept {
    return g_snap_sync_seq.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t file_mtime_ticks(const fs::path& path) {
    std::error_code ec;
    const auto t = fs::last_write_time(path, ec);
    if (ec) return 0;
    return static_cast<std::uint64_t>(t.time_since_epoch().count());
}

bool has_unique_island_source(const std::vector<CacheSnapshot>& sets) noexcept {
    if (sets.empty()) return false;
    const std::string& first_uid = sets.front().uid;
    for (std::size_t i = 1; i < sets.size(); ++i) {
        // 同一 (uid, MapKey) 下可共存多个历史 .nav 文件，属于同一岛屿来源，不应误判冲突。
        if (sets[i].uid != first_uid) return false;
    }
    return true;
}

std::vector<CacheSnapshot> select_valid_sets_for_uid(const std::vector<fs::path>& roots,
                                                     const MapKey& key,
                                                     std::string_view eff_uid,
                                                     std::vector<std::string>& rejected,
                                                     bool* out_used_relaxed) {
    if (out_used_relaxed != nullptr) *out_used_relaxed = false;
    std::vector<CacheSnapshot> out;
    const auto relaxed = layers_without_farmland();
    if (!eff_uid.empty()) {
        // 指定账号时先跨全部候选目录枚举本账号 7 层，全空再跨全部候选目录退回本账号 6 层，
        // 绝不让异账号 7 层（如其他来源残留的完整 7 层缓存）淹没移动端本账号 6 层（缺 Farmland）。
        for (const auto& root : roots) {
            auto sets = enumerate_valid_sets_impl(root, key, kRequiredLayers, rejected, eff_uid);
            out.insert(out.end(),
                       std::make_move_iterator(sets.begin()),
                       std::make_move_iterator(sets.end()));
        }
        if (out.empty()) {
            for (const auto& root : roots) {
                auto sets = enumerate_valid_sets_impl(root, key, relaxed, rejected, eff_uid);
                if (!sets.empty()) {
                    out.insert(out.end(),
                               std::make_move_iterator(sets.begin()),
                               std::make_move_iterator(sets.end()));
                    if (out_used_relaxed != nullptr) *out_used_relaxed = true;
                }
            }
        }
        if (out.empty()) {
            rejected.push_back("Uid_" + std::string(eff_uid) + ": 无匹配的 6/7 层缓存");
        }
    } else {
        // 未指定账号时统一以 6 层（缺 Farmland 可接受）收集全部有效账号，
        // 避免某异账号有 7 层而掩盖另一账号的 6 层导致误判“唯一来源”。
        for (const auto& root : roots) {
            auto sets = enumerate_valid_sets_impl(root, key, relaxed, rejected, {});
            out.insert(out.end(),
                       std::make_move_iterator(sets.begin()),
                       std::make_move_iterator(sets.end()));
        }
        if (has_unique_island_source(out)) {
            std::vector<CacheSnapshot> strict_only;
            for (const auto& s : out) {
                if (s.layer_paths.size() >= kRequiredLayers.size()) {
                    strict_only.push_back(s);
                }
            }
            if (!strict_only.empty()) {
                out = std::move(strict_only);
            } else if (!out.empty() && out_used_relaxed != nullptr) {
                *out_used_relaxed = true;
            }
        } else if (!out.empty()) {
            const bool any_strict = std::any_of(out.begin(), out.end(), [](const CacheSnapshot& s) {
                return s.layer_paths.size() >= kRequiredLayers.size();
            });
            if (!any_strict && out_used_relaxed != nullptr) {
                *out_used_relaxed = true;
            }
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [&](const CacheSnapshot& a, const CacheSnapshot& b) {
                         if (!eff_uid.empty()) {
                             const bool ma = (a.uid == eff_uid);
                             const bool mb = (b.uid == eff_uid);
                             if (ma != mb) return ma;
                         }
                         if (a.layer_paths.size() != b.layer_paths.size()) {
                             return a.layer_paths.size() > b.layer_paths.size();
                         }
                         return snapshot_max_mtime_ticks(a) > snapshot_max_mtime_ticks(b);
                     });
    return out;
}

bool path_overlaps(const fs::path& a, const fs::path& b) {
    const std::string na = path_key(a) + "/";
    const std::string nb = path_key(b) + "/";
    return na.rfind(nb, 0) == 0 || nb.rfind(na, 0) == 0;
}

bool is_sensitive_sdk_prefs_path(const fs::path& path) {
    if (path.empty()) return false;
    const std::string low = petit::common::to_lower_ascii(path.generic_string());
    if (low.find("mihoyo_sdk_preference.xml") != std::string::npos) {
        return true;
    }
    if (low.find("/shared_prefs/") != std::string::npos ||
        low.rfind("shared_prefs/", 0) == 0) {
        return true;
    }
    return false;
}

std::string shell_quote(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    out.push_back('\'');
    for (const char ch : text) {
        if (ch == '\'') {
            out += "'\\''";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('\'');
    return out;
}

#if defined(__ANDROID__)
bool is_running_as_root_euid() noexcept {
    return ::geteuid() == 0;
}

bool has_android_su_binary() noexcept {
    static constexpr std::array<const char*, 6> kSuPaths = {
        "/system/bin/su",
        "/system/xbin/su",
        "/sbin/su",
        "/vendor/bin/su",
        "/su/bin/su",
        "/debug_ramdisk/su",
    };
    for (const char* path : kSuPaths) {
        if (::access(path, X_OK) == 0) {
            return true;
        }
    }
    return false;
}

Result<bool> run_su_shell(const std::string& command) {
    if (command.empty()) {
        return Result<bool>::failure("特权复制命令为空");
    }
    const bool is_root = is_running_as_root_euid();
    if (!is_root && !has_android_su_binary()) {
        return Result<bool>::failure(format_privileged_sync_unavailable_reason(false, false));
    }
    // Root 进程（--preserve-root, euid==0）直接走受控 sh -c，避免多余 su 嵌套；
    // 仅非 Root 且系统存在可执行 su 二进制时才经 su -c 提权。
    const std::string full =
        (is_root ? "sh -c " : "su -c ") + shell_quote(command) + " >/dev/null 2>&1";
    errno = 0;
    const int rc = std::system(full.c_str());
    if (rc == 0) return Result<bool>::success(true);
    std::string msg = std::string(is_root ? "Root sh 复制通道失败 (rc=" : "su 复制通道失败 (rc=") +
                      std::to_string(rc) + ")";
    if (errno != 0) msg += "：" + petit::common::file_error_reason(errno);
    return Result<bool>::failure(std::move(msg));
}

Result<std::string> run_su_shell_capture(const std::string& command) {
    if (command.empty()) {
        return Result<std::string>::failure("特权读取命令为空");
    }
    const bool is_root = is_running_as_root_euid();
    if (!is_root && !has_android_su_binary()) {
        return Result<std::string>::failure(format_privileged_sync_unavailable_reason(false, false));
    }
    const std::string full =
        (is_root ? "sh -c " : "su -c ") + shell_quote(command) + " 2>/dev/null";
    errno = 0;
    std::FILE* pipe = ::popen(full.c_str(), "r");
    if (pipe == nullptr) {
        std::string msg = is_root ? "Root sh 管道启动失败" : "su 管道启动失败";
        if (errno != 0) msg += "：" + petit::common::file_error_reason(errno);
        return Result<std::string>::failure(std::move(msg));
    }
    std::string out;
    std::array<char, 128> buf{};
    while (out.size() < 128u) {
        const std::size_t want = std::min(buf.size(), 128u - out.size());
        const std::size_t got = std::fread(buf.data(), 1u, want, pipe);
        if (got == 0u) break;
        out.append(buf.data(), got);
    }
    const int rc = ::pclose(pipe);
    if (rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) {
        return Result<std::string>::success(std::move(out));
    }
    return Result<std::string>::failure(
        std::string(is_root ? "Root sh 管道提取失败 (rc=" : "su 管道提取失败 (rc=") +
        std::to_string(rc) + ")");
}
#else
bool is_running_as_root_euid() noexcept {
    return false;
}

bool has_android_su_binary() noexcept {
    return false;
}

Result<bool> run_su_shell(const std::string&) {
    return Result<bool>::failure("宿主机无 Android 特权复制通道");
}

Result<std::string> run_su_shell_capture(const std::string&) {
    return Result<std::string>::failure("宿主机无 Android 特权读取通道");
}
#endif

std::uint64_t file_size_u64(const fs::path& path) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    return ec ? 0 : static_cast<std::uint64_t>(sz);
}

fs::path manifest_path_for(const fs::path& dest_root,
                           const MapKey& key,
                           std::string_view uid) {
    return dest_root / ("manifest_" + key.prefix() + "_Uid_" + std::string(uid) + ".txt");
}

bool read_manifest(const fs::path& path,
                   std::string& uid,
                   std::string& source_root,
                   std::vector<std::string>& missing_layers,
                   ManifestMap& entries) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) {
            first = false;
            if (line.rfind("PETIT_BPP_SNAPSHOT_V1", 0) != 0) return false;
            continue;
        }
        if (line.rfind("uid\t", 0) == 0) {
            uid = line.substr(4);
        } else if (line.rfind("source\t", 0) == 0) {
            source_root = line.substr(7);
        } else if (line.rfind("generation\t", 0) == 0) {
            continue;
        } else if (line.rfind("missing\t", 0) == 0) {
            missing_layers.clear();
            std::string rest = line.substr(8);
            std::size_t start = 0;
            while (start <= rest.size()) {
                const std::size_t comma = rest.find(',', start);
                const std::string item = rest.substr(start, comma - start);
                if (!item.empty()) missing_layers.push_back(item);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else {
            const std::size_t t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            const std::size_t t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            const std::size_t t3 = line.find('\t', t2 + 1);
            ManifestEntry e{};
            e.size = static_cast<std::uint64_t>(std::strtoull(line.substr(0, t1).c_str(), nullptr, 10));
            e.ticks = static_cast<std::uint64_t>(std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10));
            const std::string rel = (t3 == std::string::npos)
                                        ? line.substr(t2 + 1)
                                        : line.substr(t2 + 1, t3 - t2 - 1);
            if (t3 != std::string::npos) {
                e.fnv1a64 = line.substr(t3 + 1);
            }
            entries[rel] = std::move(e);
        }
    }
    return !uid.empty();
}

Result<bool> write_manifest(const fs::path& path,
                            std::string_view uid,
                            const fs::path& source_root,
                            const std::vector<std::string>& missing_layers,
                            const ManifestMap& entries) {
    const std::uint64_t gen_seq = next_snap_sync_seq();
    std::ostringstream out;
    out << "PETIT_BPP_SNAPSHOT_V1\n";
    out << "uid\t" << uid << "\n";
    out << "source\t" << source_root.generic_string() << "\n";
    out << "generation\tsnap_" << static_cast<long long>(std::time(nullptr)) << "_" << gen_seq << "\n";
    out << "missing\t";
    for (std::size_t i = 0; i < missing_layers.size(); ++i) {
        if (i != 0) out << ',';
        out << missing_layers[i];
    }
    out << "\n";
    for (const auto& [rel, e] : entries) {
        out << e.size << '\t' << e.ticks << '\t' << rel;
        if (!e.fnv1a64.empty()) {
            out << '\t' << e.fnv1a64;
        }
        out << "\n";
    }
    std::string err;
    if (!petit::common::write_file_atomic(
            path, out.str(), petit::common::AtomicWriteMode::Fast, &err)) {
        return Result<bool>::failure(err);
    }
    return Result<bool>::success(true);
}

bool write_snapshot_manifests_for_sets(const fs::path& destination_root,
                                       const fs::path& source_root,
                                       const MapKey& key,
                                       const std::vector<CacheSnapshot>& sets) {
    bool any_written = false;
    std::set<std::string> seen_uids;
    for (const auto& snap : sets) {
        if (!seen_uids.insert(snap.uid).second) continue;
        ManifestMap entries;
        auto add_entry = [&](const fs::path& p, const std::string& rel) {
            std::uint64_t sz = 0;
            auto dig = compute_file_fnv1a64_hex(p, &sz);
            if (!dig.ok()) return false;
            entries[rel] = ManifestEntry{sz, file_mtime_ticks(p), std::move(dig.value)};
            return true;
        };
        if (!add_entry(snap.navmesh_path,
                       "Navmesh/Uid_" + snap.uid + "/" + snap.navmesh_path.filename().string())) {
            continue;
        }
        bool layers_ok = true;
        for (const auto& [layer, path] : snap.layer_paths) {
            if (!add_entry(path, "BlockTerrainInfo/Uid_" + snap.uid + "/" + path.filename().string())) {
                layers_ok = false;
                break;
            }
        }
        if (!layers_ok) continue;
        if (write_manifest(manifest_path_for(destination_root, key, snap.uid),
                           snap.uid, source_root, snap.missing_layers, entries).ok()) {
            any_written = true;
        }
    }
    return any_written;
}

} // namespace detail

// --------------------------- discovery / snapshot ---------------------------

bool is_valid_android_package_name(std::string_view pkg) noexcept {
    if (pkg.size() < 3u || pkg.size() > 128u) return false;
    if (pkg.front() == '.' || pkg.back() == '.') return false;
    bool has_dot = false;
    bool prev_dot = false;
    for (const char ch : pkg) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.';
        if (!ok) return false;
        if (ch == '.') {
            if (prev_dot) return false;
            has_dot = true;
            prev_dot = true;
        } else {
            prev_dot = false;
        }
    }
    return has_dot;
}

std::vector<fs::path> parse_bpp_cache_root_env(std::string_view raw) {
    std::vector<fs::path> out;
    std::set<std::string> seen;
    auto trim = [](std::string_view sv) -> std::string_view {
        std::size_t b = 0;
        while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) {
            ++b;
        }
        std::size_t e = sv.size();
        while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) {
            --e;
        }
        return sv.substr(b, e - b);
    };
    // 仅以 `|` 切分多候选路径，确保 Windows 盘符 `C:\...` 与单路径值零破坏。
    std::size_t start = 0;
    while (start <= raw.size()) {
        const std::size_t sep = raw.find('|', start);
        const std::string_view token =
            (sep == std::string_view::npos) ? raw.substr(start) : raw.substr(start, sep - start);
        const std::string_view clean = trim(token);
        if (!clean.empty()) {
            const fs::path p(clean);
            const std::string key = path_key(p);
            if (!key.empty() && seen.insert(key).second) {
                out.push_back(p);
            }
        }
        if (sep == std::string_view::npos) break;
        start = sep + 1u;
    }
    return out;
}

int parse_android_user_id(std::string_view raw, int fallback) noexcept {
    std::size_t b = 0;
    while (b < raw.size() && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\r' || raw[b] == '\n')) {
        ++b;
    }
    std::size_t e = raw.size();
    while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r' || raw[e - 1] == '\n')) {
        --e;
    }
    const std::string_view clean = raw.substr(b, e - b);
    if (clean.empty() || clean.size() > 6u) {
        return fallback;
    }
    int value = 0;
    for (const char ch : clean) {
        if (ch < '0' || ch > '9') {
            return fallback;
        }
        value = value * 10 + (ch - '0');
    }
    return value;
}

int resolve_game_user_id() noexcept {
    if (const auto raw = common::get_runtime_env("PETIT_GAME_USER_ID");
        raw.has_value() && !raw->empty()) {
        return parse_android_user_id(*raw, 0);
    }
    return 0;
}

std::string format_privileged_sync_unavailable_reason(bool is_root_euid, bool has_su) {
    if (is_root_euid) {
        return "Root 进程内同步未命中可用游戏缓存";
    }
    if (!has_su) {
        return "进程内直读（Shizuku/shell 身份）受限，且设备无可用 Root (su) 通道";
    }
    return "进程内直读受限，且 Root (su) 同步未命中可用游戏缓存";
}

std::vector<fs::path> collect_candidate_cache_roots(const fs::path& game_path,
                                                     std::string_view android_package) {
    std::vector<fs::path> roots;
    std::set<std::string> seen;
    auto add = [&](const fs::path& dir) {
        std::error_code ec;
        if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
        const std::string key = path_key(dir);
        if (!key.empty() && seen.insert(key).second) roots.push_back(dir);
    };
    auto add_if_has_navmesh = [&](const fs::path& dir) {
        std::error_code ec;
        if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
        if (fs::is_directory(dir / "Navmesh", ec) &&
            fs::is_directory(dir / "BlockTerrainInfo", ec)) {
            add(dir);
        }
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            const auto sub = entry.path();
            if (fs::is_directory(sub / "Navmesh", ec) &&
                fs::is_directory(sub / "BlockTerrainInfo", ec)) {
                std::string tmp_uid;
                // 兼容历史同步布局 <dir>/Uid_<uid>/{Navmesh,BlockTerrainInfo}：
                // 此时缓存根目录是 dir 本身，而非 Uid_<uid> 子目录。
                if (is_uid_dir_name(sub.filename().string(), tmp_uid)) {
                    add(dir);
                } else {
                    add(sub);
                }
            }
        }
    };

#if !defined(__ANDROID__)
    const auto allow_host_locallow = common::get_runtime_env("PETIT_ALLOW_HOST_LOCALLOW_CACHE");
    if (allow_host_locallow.has_value() && *allow_host_locallow == "1") {
        if (const auto local = common::get_runtime_env("LOCALAPPDATA");
            local.has_value() && !local->empty()) {
            const fs::path mihoyo = fs::path(*local).parent_path() / "LocalLow" / "miHoYo";
            std::error_code ec;
            if (fs::is_directory(mihoyo, ec)) {
                for (const auto& entry : fs::directory_iterator(mihoyo, ec)) {
                    if (ec) break;
                    if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
                }
            }
        }
        if (const auto profile = common::get_runtime_env("USERPROFILE");
            profile.has_value() && !profile->empty()) {
            const fs::path mihoyo = fs::path(*profile) / "AppData" / "LocalLow" / "miHoYo";
            std::error_code ec;
            if (fs::is_directory(mihoyo, ec)) {
                for (const auto& entry : fs::directory_iterator(mihoyo, ec)) {
                    if (ec) break;
                    if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
                }
            }
        }
    }
#endif
    if (const auto env_p = common::get_runtime_env("PETIT_BPP_CACHE_ROOT");
        env_p.has_value() && !env_p->empty()) {
        for (const auto& candidate : parse_bpp_cache_root_env(*env_p)) {
            add_if_has_navmesh(candidate);
        }
    }
    if (!android_package.empty()) {
        const std::string pkg(android_package);
        const int game_uid = resolve_game_user_id();
        const std::string uid_s = std::to_string(game_uid);
        add_if_has_navmesh(fs::path("/storage/emulated/" + uid_s + "/Android/data/" + pkg + "/files"));
        if (game_uid == 0) {
            add_if_has_navmesh(fs::path("/sdcard/Android/data/" + pkg + "/files"));
            add_if_has_navmesh(fs::path("/storage/self/primary/Android/data/" + pkg + "/files"));
            add_if_has_navmesh(fs::path("/data/data/" + pkg + "/files"));
        }
        add_if_has_navmesh(fs::path("/data/user/" + uid_s + "/" + pkg + "/files"));
        add_if_has_navmesh(fs::path("/data/user_de/" + uid_s + "/" + pkg + "/files"));
        // root / SELinux 上下文下可见的 FUSE 后端路径（按实际 game_uid 映射，避免分身误读 user 0）。
        add_if_has_navmesh(fs::path("/data/media/" + uid_s + "/Android/data/" + pkg + "/files"));
    }
    if (!game_path.empty()) {
        std::error_code ec;
        fs::path exe_dir;
        if (fs::is_regular_file(game_path, ec)) {
            exe_dir = game_path.parent_path();
        } else if (fs::is_directory(game_path, ec)) {
            exe_dir = game_path;
        }
        if (!exe_dir.empty()) {
            add_if_has_navmesh(exe_dir);
            for (const auto& entry : fs::directory_iterator(exe_dir, ec)) {
                if (ec) break;
                if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
            }
        }
    }
    return roots;
}

std::vector<CacheSnapshot> enumerate_valid_sets(const fs::path& root,
                                                const MapKey& key,
                                                std::span<const std::string_view> required_layers,
                                                std::string_view only_uid) {
    std::vector<std::string> rejected;
    return enumerate_valid_sets_impl(root, key, required_layers, rejected, only_uid);
}

std::string parse_uid_from_sdk_prefs_xml(std::string_view xml_text) {
    static constexpr std::array<std::string_view, 4> kKeys = {
        "uid_for_jpush", "last_login_uid", "current_uid", "account_uid"};
    for (const auto key : kKeys) {
        const std::string needle = "name=\"" + std::string(key) + "\"";
        const std::size_t pos = xml_text.find(needle);
        if (pos == std::string_view::npos) continue;
        const std::size_t gt = xml_text.find('>', pos + needle.size());
        if (gt == std::string_view::npos) continue;
        const std::size_t lt = xml_text.find('<', gt + 1u);
        if (lt == std::string_view::npos || lt <= gt + 1u) continue;
        const std::string uid = sanitize_digits_uid(xml_text.substr(gt + 1u, lt - gt - 1u));
        if (!uid.empty()) return uid;
    }
    return {};
}

CacheDiscovery discover_cache_snapshots(const MapKey& key,
                                        const fs::path& game_path,
                                        std::string_view android_package,
                                        std::string_view preferred_uid) {
    CacheDiscovery result;
    result.candidate_roots = collect_candidate_cache_roots(game_path, android_package);
    std::vector<std::string> rejected;
    result.snapshots = select_valid_sets_for_uid(
        result.candidate_roots, key, preferred_uid, rejected, &result.used_relaxed_farmland);
    result.rejected = std::move(rejected);
    return result;
}

std::string build_privileged_extract_uid_command(std::string_view android_package) {
    if (!is_valid_android_package_name(android_package)) {
        return {};
    }
    const std::string pkg(android_package);
    const int game_uid = resolve_game_user_id();
    const std::string uid_s = std::to_string(game_uid);
    // 严格只读管道：不落盘、不 cp、不 chmod，仅用 POSIX awk 提取 4 个候选键中的 5-16 位纯数字 UID 到 stdout。
    // 八进制 \076 / \074 对应 '>' / '<'，避免命令字符串出现重定向符，且完全兼容 Android toybox/busybox/nawk。
    std::ostringstream cmd;
    cmd << "for P in ";
    if (game_uid == 0) {
        cmd << shell_quote("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << " ";
    }
    cmd << shell_quote("/data/user/" + uid_s + "/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << "; do "
        << "if [ -f \"$P\" ] && [ ! -L \"$P\" ]; then "
        << "awk 'BEGIN{k[1]=\"uid_for_jpush\";k[2]=\"last_login_uid\";k[3]=\"current_uid\";k[4]=\"account_uid\"} "
        << "{for(i=1;i<=4;i++){if(f[i]!=\"\")continue;n=\"name=\\\"\"k[i]\"\\\"\";p=index($0,n);if(p==0)continue;"
        << "r=substr($0,p+length(n));g=index(r,\"\\076\");if(g==0)continue;r=substr(r,g+1);"
        << "l=index(r,\"\\074\");if(l<=1)continue;r=substr(r,1,l-1);"
        << "if(match(r,/[0-9]+/)){u=substr(r,RSTART,RLENGTH);if(length(u)>=5&&length(u)<=16)f[i]=u}}} "
        << "END{for(i=1;i<=4;i++){if(f[i]!=\"\"){print f[i];exit 0}}exit 1}' \"$P\" && exit 0; "
        << "fi; done; exit 1";
    return cmd.str();
}

std::string build_privileged_copy_file_command(const fs::path& source, const fs::path& destination) {
    if (source.empty() || destination.empty() ||
        is_sensitive_sdk_prefs_path(source) || is_sensitive_sdk_prefs_path(destination)) {
        return {};
    }
    std::ostringstream cmd;
    const fs::path parent = destination.parent_path();
    if (!parent.empty()) {
        cmd << "D=" << shell_quote(parent.string()) << "; mkdir -p \"$D\" && ";
    }
    const std::string quoted_src = shell_quote(source.string());
    const std::string quoted_dst = shell_quote(destination.string());
    cmd << "[ -f " << quoted_src << " ] && [ ! -L " << quoted_src
        << " ] && [ ! -L " << quoted_dst
        << " ] && cp -p " << quoted_src << " " << quoted_dst << " && { ";
    if (!parent.empty()) {
        cmd << "O=$(stat -c '%u:%g' \"$D\" 2>/dev/null); "
            << "[ -n \"$O\" ] && [ ! -L " << quoted_dst << " ] && chown \"$O\" " << quoted_dst << " 2>/dev/null || true; ";
    }
    cmd << "[ ! -L " << quoted_dst << " ] && chmod 0600 " << quoted_dst << "; }";
    return cmd.str();
}

Result<bool> privileged_copy_file(const fs::path& source, const fs::path& destination) {
    if (is_sensitive_sdk_prefs_path(source) || is_sensitive_sdk_prefs_path(destination)) {
        return Result<bool>::failure("安全护栏拒绝复制游戏私有 shared_prefs / SDK 偏好设置文件");
    }
    auto direct = copy_file_shared(source, destination);
    if (direct.ok()) return direct;
#if defined(__ANDROID__)
    std::error_code ec;
    if (destination.has_parent_path()) fs::create_directories(destination.parent_path(), ec);
    const std::string command = build_privileged_copy_file_command(source, destination);
    if (command.empty()) {
        return Result<bool>::failure("特权复制命令构造失败或命中安全拦截");
    }
    auto raised = run_su_shell(command);
    if (raised.ok()) {
        if (fs::is_regular_file(destination, ec) && file_size_u64(destination) > 0) {
            return Result<bool>::success(true);
        }
        return Result<bool>::failure("su 复制后目标文件不可读");
    }
    return Result<bool>::failure(direct.error + "；" + raised.error);
#else
    return direct;
#endif
}

std::string hash_active_account_uid(std::string_view uid, std::string_view salt) {
    const std::string clean = sanitize_digits_uid(uid);
    if (clean.empty() || salt.empty()) {
        return {};
    }
    std::string payload;
    payload.reserve(salt.size() + 1u + clean.size());
    payload.append(salt);
    payload.push_back(':');
    payload.append(clean);
    return petit::common::sha256_hex_lower(payload);
}

Result<bool> save_active_account_uid(const fs::path& snapshot_root, std::string_view uid) {
    const std::string clean = sanitize_digits_uid(uid);
    if (clean.empty() || snapshot_root.empty()) {
        return Result<bool>::failure("无效的活跃账号 UID 或快照目录");
    }
    std::error_code ec;
    fs::create_directories(snapshot_root, ec);
    const std::string salt = generate_random_uid_salt_hex();
    const std::string digest = hash_active_account_uid(clean, salt);
    if (digest.empty()) {
        return Result<bool>::failure("生成活跃账号加盐哈希失败");
    }
    const fs::path hash_file = snapshot_root / "active_uid_hash.txt";
    std::string err;
    if (!petit::common::write_file_atomic(
            hash_file,
            "salted_sha256_v1:" + salt + ":" + digest + "\n",
            petit::common::AtomicWriteMode::Fast,
            &err)) {
        return Result<bool>::failure(err);
    }
    fs::permissions(hash_file,
                    fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    // 清理旧版可能残留的明文 UID 文件与私有 SDK XML 副本，确保快照目录零明文敏感落盘。
    fs::remove(snapshot_root / "active_uid.txt", ec);
    fs::remove(snapshot_root / "mihoyo_sdk_preference.xml", ec);
    return Result<bool>::success(true);
}

std::string resolve_active_account_uid(const fs::path& snapshot_root,
                                       const fs::path& game_path,
                                       std::string_view android_package) {
    if (!snapshot_root.empty()) {
        std::error_code rm_ec;
        fs::remove(snapshot_root / "mihoyo_sdk_preference.xml", rm_ec);
    }
    auto try_xml_file = [](const fs::path& xml_path) -> std::string {
        if (xml_path.empty()) return {};
        auto bytes = read_file_bytes(xml_path);
        if (!bytes.ok() || bytes.value.empty()) return {};
        return parse_uid_from_sdk_prefs_xml(
            std::string_view(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size()));
    };
    auto try_txt_file = [](const fs::path& txt_path) -> std::string {
        if (txt_path.empty()) return {};
        auto bytes = read_file_bytes(txt_path);
        if (!bytes.ok() || bytes.value.empty()) return {};
        return sanitize_digits_uid(
            std::string_view(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size()));
    };

    if (const auto env_uid = common::get_runtime_env("PETIT_ACTIVE_UID");
        env_uid.has_value() && !env_uid->empty()) {
        if (const std::string u = sanitize_digits_uid(*env_uid); !u.empty()) return u;
    }

    std::vector<fs::path> xml_candidates;
    if (!game_path.empty()) {
        xml_candidates.push_back(game_path / "shared_prefs" / "mihoyo_sdk_preference.xml");
        xml_candidates.push_back(game_path / "mihoyo_sdk_preference.xml");
        if (game_path.has_parent_path()) {
            xml_candidates.push_back(game_path.parent_path() / "shared_prefs" / "mihoyo_sdk_preference.xml");
        }
    }
    if (is_valid_android_package_name(android_package)) {
        const std::string pkg(android_package);
        const int game_uid = resolve_game_user_id();
        const std::string uid_s = std::to_string(game_uid);
        if (game_uid == 0) {
            xml_candidates.emplace_back("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml");
        }
        xml_candidates.emplace_back("/data/user/" + uid_s + "/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml");
    }
    for (const auto& xp : xml_candidates) {
        if (const std::string u = try_xml_file(xp); !u.empty()) {
            if (!snapshot_root.empty()) (void)save_active_account_uid(snapshot_root, u);
            return u;
        }
    }

#if defined(__ANDROID__)
    if (is_valid_android_package_name(android_package)) {
        const std::string cmd = build_privileged_extract_uid_command(android_package);
        if (!cmd.empty()) {
            auto captured = run_su_shell_capture(cmd);
            if (captured.ok()) {
                if (const std::string u = sanitize_digits_uid(captured.value); !u.empty()) {
                    if (!snapshot_root.empty()) {
                        (void)save_active_account_uid(snapshot_root, u);
                    }
                    return u;
                }
            }
        }
    }
#endif

    if (!snapshot_root.empty()) {
        if (const std::string u = resolve_uid_from_salted_hash_file(snapshot_root, game_path); !u.empty()) {
            return u;
        }
    }
    if (!game_path.empty()) {
        if (const std::string u = try_txt_file(game_path / "active_uid.txt"); !u.empty()) {
            return u;
        }
    }
    return {};
}

} // namespace petit::nav::bpp
