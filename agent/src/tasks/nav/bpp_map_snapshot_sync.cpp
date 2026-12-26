// BPP 缓存快照同步与场景枚举：快照清单收口、Android su 批量增量同步、
// 已同步快照离线回退加载、两阶段暂存提交/回滚同步与场景地图键动态枚举。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;
using namespace detail;

// 优先消费 Kotlin 特权侧动态注入的 `PETIT_BPP_CACHE_ROOT`（支持 `|` 多候选目录），
// 再合并显式 game_path，最后才以动态 `PETIT_GAME_USER_ID` 对应的固定列表作无注入兜底。
[[maybe_unused]] std::vector<fs::path> collect_privileged_sync_roots(
    const fs::path& game_path,
    std::string_view android_package) {
    std::vector<fs::path> roots;
    std::set<std::string> seen;
    auto push_unique = [&](const fs::path& p) {
        if (p.empty()) return;
        const std::string k = path_key(p);
        if (!k.empty() && seen.insert(k).second) {
            roots.push_back(p);
        }
    };

    if (const auto env_p = common::get_runtime_env("PETIT_BPP_CACHE_ROOT");
        env_p.has_value() && !env_p->empty()) {
        for (const auto& candidate : parse_bpp_cache_root_env(*env_p)) {
            push_unique(candidate);
        }
    }
    if (!game_path.empty()) {
        std::error_code ec;
        push_unique(fs::is_regular_file(game_path, ec) ? game_path.parent_path() : game_path);
    }
    const std::string pkg =
        is_valid_android_package_name(android_package) ? std::string(android_package) : std::string{};
    if (!pkg.empty()) {
        const int game_uid = resolve_game_user_id();
        const std::string uid_s = std::to_string(game_uid);
        push_unique(fs::path("/storage/emulated/" + uid_s + "/Android/data/" + pkg + "/files"));
        if (game_uid == 0) {
            push_unique(fs::path("/sdcard/Android/data/" + pkg + "/files"));
            push_unique(fs::path("/storage/self/primary/Android/data/" + pkg + "/files"));
        }
        push_unique(fs::path("/data/media/" + uid_s + "/Android/data/" + pkg + "/files"));
        if (game_uid == 0) {
            push_unique(fs::path("/data/data/" + pkg + "/files"));
        }
        push_unique(fs::path("/data/user/" + uid_s + "/" + pkg + "/files"));
    }
    return roots;
}

// 无权限列出游戏缓存时，用 root 只拷贝当前 map 的 Navmesh + BTID 文件；
// 严禁复制游戏私有 mihoyo_sdk_preference.xml 或执行 chmod -R a+rX 放权，
// cp -p -u 按源 mtime 增量，仅将目标子目录归属对齐到快照目录所有者并收紧为仅所有者可读写。
[[maybe_unused]] Result<bool> privileged_sync_tree(const fs::path& destination_root,
                                  const MapKey& key,
                                  const fs::path& game_path,
                                  std::string_view android_package,
                                  std::string_view preferred_uid = {}) {
    if (destination_root.empty()) return Result<bool>::failure("快照目录为空");
    {
        std::error_code rm_ec;
        fs::remove(destination_root / "mihoyo_sdk_preference.xml", rm_ec);
    }
    const bool is_root = is_running_as_root_euid();
    const bool has_su = has_android_su_binary();
    if (!is_root && !has_su) {
        return Result<bool>::failure(format_privileged_sync_unavailable_reason(false, false));
    }
    const std::string pkg =
        is_valid_android_package_name(android_package) ? std::string(android_package) : std::string{};
    const std::vector<fs::path> roots = collect_privileged_sync_roots(game_path, pkg);
    for (const auto& root : roots) {
        const std::string cmd = build_privileged_sync_tree_command(destination_root, root, key);
        if (cmd.empty()) continue;
        auto res = run_su_shell(cmd);
        if (!res.ok()) continue;
        if (finalize_synced_snapshot_manifests(destination_root, root, key, preferred_uid, pkg)) {
            return Result<bool>::success(true);
        }
    }
    return Result<bool>::failure(format_privileged_sync_unavailable_reason(is_root, has_su));
}

// 单次特权批量增量同步指定 scene 下全部地图模板的 Navmesh + BTID，绝不复制敏感 XML 或放权 chmod。
[[maybe_unused]] Result<bool> privileged_sync_scene_caches(const fs::path& destination_root,
                                          int scene,
                                          const fs::path& game_path,
                                          std::string_view android_package) {
    if (destination_root.empty()) return Result<bool>::failure("快照目录为空");
    {
        std::error_code rm_ec;
        fs::remove(destination_root / "mihoyo_sdk_preference.xml", rm_ec);
    }
    const bool is_root = is_running_as_root_euid();
    const bool has_su = has_android_su_binary();
    if (!is_root && !has_su) {
        return Result<bool>::failure(format_privileged_sync_unavailable_reason(false, false));
    }
    const std::string pkg =
        is_valid_android_package_name(android_package) ? std::string(android_package) : std::string{};
    const std::vector<fs::path> roots = collect_privileged_sync_roots(game_path, pkg);
    for (const auto& root : roots) {
        const std::string cmd = build_privileged_sync_scene_command(destination_root, root, scene);
        if (cmd.empty()) continue;
        if (run_su_shell(cmd).ok()) {
            std::error_code ec;
            if (fs::is_directory(destination_root / "Navmesh", ec) &&
                fs::is_directory(destination_root / "BlockTerrainInfo", ec)) {
                return Result<bool>::success(true);
            }
        }
    }
    return Result<bool>::failure(format_privileged_sync_unavailable_reason(is_root, has_su));
}

Result<CacheSnapshot> try_load_manifest_file(const fs::path& destination_root,
                                             const MapKey& key,
                                             const fs::path& manifest_path) {
    std::string uid, source_root;
    std::vector<std::string> missing_layers;
    ManifestMap entries;
    if (!read_manifest(manifest_path, uid, source_root, missing_layers, entries)) {
        return Result<CacheSnapshot>::failure("读取快照 manifest 失败");
    }
    // 核验 manifest 文件名中的 UID 与正文 uid 字段一致，防止跨账号错绑。
    const std::string mf_name = manifest_path.filename().string();
    const std::string mf_prefix = "manifest_" + key.prefix() + "_Uid_";
    if (mf_name.rfind(mf_prefix, 0) == 0 && mf_name.size() > mf_prefix.size() + 4u &&
        mf_name.substr(mf_name.size() - 4u) == ".txt") {
        const std::string file_uid = mf_name.substr(mf_prefix.size(), mf_name.size() - mf_prefix.size() - 4u);
        if (!file_uid.empty() && file_uid != uid) {
            return Result<CacheSnapshot>::failure("快照 manifest 文件名 UID 与正文不一致");
        }
    }
    CacheSnapshot snap{};
    snap.root = destination_root;
    snap.uid = uid;
    snap.source_root = source_root;
    snap.missing_layers = missing_layers;
    std::error_code ec;
    bool files_ok = true;
    for (const auto& [rel, meta] : entries) {
        const fs::path p = destination_root / rel;
        if (!fs::is_regular_file(p, ec) || ec) {
            files_ok = false;
            break;
        }
        if (meta.size > 0 && file_size_u64(p) != meta.size) {
            files_ok = false;
            break;
        }
        if (!meta.fnv1a64.empty()) {
            std::uint64_t actual_sz = 0;
            auto dig = compute_file_fnv1a64_hex(p, &actual_sz);
            if (!dig.ok() || dig.value != meta.fnv1a64 ||
                (meta.size > 0 && actual_sz != meta.size)) {
                files_ok = false;
                break;
            }
        }
        if (rel.find("/Navmesh/") != std::string::npos || rel.rfind("Navmesh/", 0) == 0) {
            if (navmesh_name_matches(p.filename().string(), key.prefix())) {
                snap.navmesh_path = p;
            }
        } else {
            const std::string name = p.filename().string();
            const std::string head = key.prefix() + "_";
            if (name.size() > head.size() + 4u &&
                name.rfind(head, 0) == 0 &&
                name.substr(name.size() - 4u) == ".bin") {
                const std::string layer = name.substr(head.size(), name.size() - head.size() - 4u);
                if (layer_from_name(layer).has_value()) snap.layer_paths[layer] = p;
            }
        }
    }
    if (files_ok) {
        for (const auto req_layer : layers_without_farmland()) {
            if (snap.layer_paths.find(std::string(req_layer)) == snap.layer_paths.end()) {
                files_ok = false;
                break;
            }
        }
    }
    if (!files_ok || snap.navmesh_path.empty()) {
        return Result<CacheSnapshot>::failure("快照 manifest 引用的缓存文件缺失或不完整");
    }
    if (snap.missing_layers.empty()) {
        for (const auto layer : kRequiredLayers) {
            if (snap.layer_paths.find(std::string(layer)) == snap.layer_paths.end()) {
                snap.missing_layers.emplace_back(layer);
            }
        }
    }
    return Result<CacheSnapshot>::success(std::move(snap));
}

Result<CacheSnapshot> load_synced_snapshot_impl(const fs::path& destination_root,
                                                const MapKey& key,
                                                std::string_view preferred_uid,
                                                bool allow_retry) {
    if (destination_root.empty()) return Result<CacheSnapshot>::failure("快照目录为空");
    // 兼容历史遗留的 "__any__" 占位值，避免被当成字面数字 UID 造成失配或回环。
    const bool wildcard_uid = (preferred_uid == "__any__");
    const std::string eff_uid =
        wildcard_uid ? std::string{}
                     : (preferred_uid.empty()
                            ? resolve_active_account_uid(destination_root, {}, {})
                            : std::string(preferred_uid));

    struct ManifestCandidate {
        fs::path path;
        std::string uid;
        std::uint64_t ticks = 0;
        bool uid_match = false;
    };

    std::error_code ec;
    std::vector<ManifestCandidate> manifests;
    const std::string prefix = "manifest_" + key.prefix() + "_Uid_";
    for (const auto& entry : fs::directory_iterator(destination_root, ec)) {
        if (ec) break;
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0 || name.size() <= prefix.size() + 4u ||
            name.substr(name.size() - 4u) != ".txt") {
            continue;
        }
        ManifestCandidate cand{};
        cand.path = entry.path();
        cand.uid = name.substr(prefix.size(), name.size() - prefix.size() - 4u);
        cand.ticks = file_mtime_ticks(entry.path());
        cand.uid_match = (!eff_uid.empty() && cand.uid == eff_uid);
        manifests.push_back(std::move(cand));
    }

    std::stable_sort(manifests.begin(), manifests.end(),
                     [](const ManifestCandidate& a, const ManifestCandidate& b) {
                         if (a.uid_match != b.uid_match) return a.uid_match;
                         if (a.ticks != b.ticks) return a.ticks > b.ticks;
                         return a.path.filename().string() < b.path.filename().string();
                     });

    // 1. 优先校验活跃 UID 对应的 manifest（未指定 UID 时仅在有效来源唯一时返回，拒绝多账号盲选）。
    //    若目标 UID 已存在 manifest 但校验失败（摘要/长度/文件缺失），绝不退回裸目录枚举加载半写入副本！
    bool saw_matching_uid_manifest = false;
    if (!eff_uid.empty()) {
        for (const auto& cand : manifests) {
            if (!cand.uid_match) continue;
            saw_matching_uid_manifest = true;
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) return loaded;
        }
        if (saw_matching_uid_manifest) {
            return Result<CacheSnapshot>::failure(
                "已同步快照 manifest 校验失败（文件缺失或内容摘要不一致），拒绝降级读取未校验副本");
        }
    } else if (!manifests.empty()) {
        std::vector<CacheSnapshot> valid_loaded;
        for (const auto& cand : manifests) {
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) valid_loaded.push_back(std::move(loaded.value));
        }
        if (!valid_loaded.empty()) {
            if (!has_unique_island_source(valid_loaded)) {
                return Result<CacheSnapshot>::failure("地图来源不唯一：未指定 UID 且存在多个有效账号快照");
            }
            return Result<CacheSnapshot>::success(std::move(valid_loaded.front()));
        }
        return Result<CacheSnapshot>::failure(
            "已同步快照 manifest 校验失败（文件缺失或内容摘要不一致）");
    }

    // 2. 兼容无 manifest 或活跃 UID 尚未写 manifest 的已同步目录
    //    （双布局枚举 + 按 eff_uid 先 7 层后 6 层，防止异账号 7 层淹没本账号 6 层）。
    std::vector<std::string> rejected;
    const std::vector<fs::path> single_root = {destination_root};
    auto sets = select_valid_sets_for_uid(single_root, key, eff_uid, rejected, nullptr);
    if (!sets.empty()) {
        if (eff_uid.empty() && !has_unique_island_source(sets)) {
            return Result<CacheSnapshot>::failure("地图来源不唯一：未指定 UID 且目录存在多个账号缓存");
        }
        return Result<CacheSnapshot>::success(std::move(sets.front()));
    }

    // 3. 显式有界重试硬护栏：仅在 allow_retry=true 且存在未尝试的其它账号 manifest 时，
    //    非递归逐一兜底校验最多 1 轮，彻底消除无限递归栈溢出风险。
    if (allow_retry && !wildcard_uid && !eff_uid.empty()) {
        for (const auto& cand : manifests) {
            if (cand.uid_match) continue;
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) return loaded;
        }
    }

    if (!manifests.empty()) {
        return Result<CacheSnapshot>::failure("已同步快照 manifest 校验失败或对应缓存文件缺失");
    }
    return Result<CacheSnapshot>::failure("无已同步快照 manifest");
}

Result<CacheSnapshot> sync_read_only_snapshot_impl(const fs::path& destination_root,
                                                   const MapKey& key,
                                                   const fs::path& game_path,
                                                   std::string_view android_package,
                                                   std::string_view preferred_uid) {
    if (destination_root.empty()) {
        return Result<CacheSnapshot>::failure("快照目标目录为空");
    }
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(destination_root, game_path, android_package)
                                    : std::string(preferred_uid);
    auto discovery = discover_cache_snapshots(key, game_path, android_package, eff_uid);
    if (discovery.snapshots.empty()) {
#if defined(__ANDROID__)
        std::error_code ignore_ec;
        fs::create_directories(destination_root, ignore_ec);
        if (privileged_sync_tree(destination_root, key, game_path, android_package, eff_uid).ok()) {
            const std::string post_uid = eff_uid.empty()
                                             ? resolve_active_account_uid(destination_root, game_path, android_package)
                                             : eff_uid;
            auto synced = load_synced_snapshot(destination_root, key, post_uid);
            if (synced.ok()) return synced;
        }
#endif
        auto cached = load_synced_snapshot(destination_root, key, eff_uid);
        if (cached.ok()) return cached;
        std::string msg = "未找到完整的 " + key.prefix() +
                          " 地形数据（BTID 7 层 + Navmesh）；候选目录=" +
                          std::to_string(discovery.candidate_roots.size());
        if (!discovery.rejected.empty()) {
            msg += "；诊断=";
            for (std::size_t i = 0; i < discovery.rejected.size() && i < 8; ++i) {
                if (i != 0) msg += " | ";
                msg += discovery.rejected[i];
            }
        }
        return Result<CacheSnapshot>::failure(std::move(msg));
    }
    if (eff_uid.empty() && !has_unique_island_source(discovery.snapshots)) {
        return Result<CacheSnapshot>::failure(
            "地图来源不唯一：未识别当前账号 UID 且缓存中存在多个不同账号");
    }
    const CacheSnapshot& latest = discovery.snapshots.front();
    const fs::path dest_full = fs::absolute(destination_root).lexically_normal();
    const fs::path src_full = fs::absolute(latest.root).lexically_normal();
    if (path_overlaps(dest_full, src_full)) {
        return Result<CacheSnapshot>::failure("快照目标目录不能与游戏缓存目录重叠: " +
                                              dest_full.string());
    }
    const fs::path manifest_path = manifest_path_for(dest_full, key, latest.uid);
    ManifestMap previous;
    std::string previous_uid, previous_source;
    std::vector<std::string> previous_missing;
    (void)read_manifest(manifest_path, previous_uid, previous_source, previous_missing, previous);

    std::vector<fs::path> input_paths;
    std::vector<std::string> input_layers;
    std::vector<std::string> input_rels;
    // 统一采用规范目录布局 <dest>/Navmesh/Uid_<uid>/ 与 <dest>/BlockTerrainInfo/Uid_<uid>/，
    // 与 privileged_sync_tree、游戏源缓存及 enumerate_valid_sets_impl 保持 100% 一致。
    input_paths.push_back(latest.navmesh_path);
    input_rels.push_back("Navmesh/Uid_" + latest.uid + "/" +
                         latest.navmesh_path.filename().string());
    for (const auto& layer : kRequiredLayers) {
        const auto it = latest.layer_paths.find(std::string(layer));
        if (it != latest.layer_paths.end()) {
            input_paths.push_back(it->second);
            input_layers.emplace_back(layer);
            input_rels.push_back("BlockTerrainInfo/Uid_" + latest.uid + "/" +
                                 it->second.filename().string());
        }
    }

    std::error_code ec;
    fs::create_directories(dest_full, ec);
    if (ec) {
        return Result<CacheSnapshot>::failure("创建快照根目录失败: " + dest_full.string());
    }
    struct StagedSyncFile {
        fs::path tmp;
        fs::path dst;
        fs::path bak;
        bool had_backup = false;
        bool committed = false;
    };
    const std::uint64_t sync_seq = detail::next_snap_sync_seq();
    const std::string sync_tag = ".sync." + std::to_string(sync_seq);
    std::vector<StagedSyncFile> staged_sync;
    auto cleanup_sync_tmps = [&]() {
        std::error_code rm_ec;
        for (const auto& sf : staged_sync) {
            if (!sf.committed) fs::remove(sf.tmp, rm_ec);
        }
    };
    auto rollback_sync = [&]() {
        std::error_code rb_ec;
        for (const auto& sf : staged_sync) {
            if (sf.committed) {
                if (sf.had_backup) {
                    (void)atomic_replace_file(sf.bak, sf.dst);
                } else {
                    fs::remove(sf.dst, rb_ec);
                }
            }
            fs::remove(sf.tmp, rb_ec);
            fs::remove(sf.bak, rb_ec);
        }
    };

    // 阶段 1：全部变动文件先暂存拷贝并校验源稳定性与摘要，任一失败零污染现用快照。
    ManifestMap current;
    for (std::size_t i = 0; i < input_paths.size(); ++i) {
        const fs::path& src = input_paths[i];
        const fs::path dst = dest_full / input_rels[i];
        const auto sz = fs::file_size(src, ec);
        if (ec) {
            const bool same_source =
                previous_source.empty() || previous_source == latest.source_root.generic_string();
            const auto pit = previous.find(input_rels[i]);
            std::error_code dst_ec;
            if (same_source && pit != previous.end() && fs::is_regular_file(dst, dst_ec) && !dst_ec) {
                std::uint64_t dst_sz = 0;
                auto dst_dig = compute_file_fnv1a64_hex(dst, &dst_sz);
                const bool size_ok = (pit->second.size > 0 && dst_sz == pit->second.size);
                const bool digest_ok =
                    pit->second.fnv1a64.empty() || (dst_dig.ok() && pit->second.fnv1a64 == dst_dig.value);
                if (dst_dig.ok() && size_ok && digest_ok) {
                    ManifestEntry reused = pit->second;
                    if (reused.fnv1a64.empty()) {
                        reused.fnv1a64 = std::move(dst_dig.value);
                    }
                    current[input_rels[i]] = std::move(reused);
                    continue;
                }
            }
            StagedSyncFile sf{};
            sf.dst = dst;
            sf.tmp = dst;
            sf.tmp += ".tmp" + sync_tag;
            sf.bak = dst;
            sf.bak += ".bak" + sync_tag;
            auto copied = privileged_copy_file(src, sf.tmp);
            if (!copied.ok()) {
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(copied.error);
            }
            std::uint64_t now_sz = 0;
            auto dig = compute_file_fnv1a64_hex(sf.tmp, &now_sz);
            if (!dig.ok()) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(dig.error);
            }
            current[input_rels[i]] = ManifestEntry{now_sz, 0, std::move(dig.value)};
            staged_sync.push_back(std::move(sf));
            continue;
        }
        const auto ticks = file_mtime_ticks(src);
        ManifestEntry entry{static_cast<std::uint64_t>(sz), ticks, {}};
        const auto pit = previous.find(input_rels[i]);
        const bool same_source = previous_source.empty() || previous_source == latest.source_root.generic_string();
        bool unchanged = same_source && pit != previous.end() && pit->second.size == entry.size &&
                         pit->second.ticks == entry.ticks &&
                         fs::is_regular_file(dst, ec) &&
                         file_size_u64(dst) == entry.size;
        if (unchanged) {
            std::uint64_t src_sz = 0;
            std::uint64_t dst_sz = 0;
            auto src_dig = compute_file_fnv1a64_hex(src, &src_sz);
            auto dst_dig = compute_file_fnv1a64_hex(dst, &dst_sz);
            if (src_dig.ok() && dst_dig.ok() && src_sz == entry.size && dst_sz == entry.size &&
                src_dig.value == dst_dig.value &&
                (pit->second.fnv1a64.empty() || pit->second.fnv1a64 == dst_dig.value)) {
                entry.fnv1a64 = std::move(dst_dig.value);
            } else {
                unchanged = false;
            }
        }
        if (!unchanged) {
            StagedSyncFile sf{};
            sf.dst = dst;
            sf.tmp = dst;
            sf.tmp += ".tmp" + sync_tag;
            sf.bak = dst;
            sf.bak += ".bak" + sync_tag;
            auto copied = privileged_copy_file(src, sf.tmp);
            if (!copied.ok()) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(copied.error);
            }
            const auto after_sz = fs::file_size(src, ec);
            const auto after_ticks = file_mtime_ticks(src);
            if (ec || static_cast<std::uint64_t>(after_sz) != entry.size ||
                after_ticks != entry.ticks) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(
                    "拷贝过程中游戏缓存发生更新，请稍后重试");
            }
            std::uint64_t staged_sz = 0;
            auto dig = compute_file_fnv1a64_hex(sf.tmp, &staged_sz);
            if (!dig.ok() || staged_sz != entry.size) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure("校验暂存快照文件摘要失败");
            }
            entry.fnv1a64 = std::move(dig.value);
            staged_sync.push_back(std::move(sf));
        }
        current[input_rels[i]] = std::move(entry);
    }

    // 阶段 2：备份将被覆写的旧快照副本，批量原子替换后最后提交 manifest。
    for (auto& sf : staged_sync) {
        if (fs::is_regular_file(sf.dst, ec) && !ec) {
            fs::copy_file(sf.dst, sf.bak, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                rollback_sync();
                return Result<CacheSnapshot>::failure("备份旧快照文件失败: " + sf.dst.string());
            }
            sf.had_backup = true;
        }
    }
    for (auto& sf : staged_sync) {
        auto rep = atomic_replace_file(sf.tmp, sf.dst);
        if (!rep.ok()) {
            rollback_sync();
            return Result<CacheSnapshot>::failure(rep.error);
        }
        sf.committed = true;
    }
    auto manifest_saved = write_manifest(manifest_path, latest.uid, latest.source_root,
                                         latest.missing_layers, current);
    if (!manifest_saved.ok()) {
        rollback_sync();
        return Result<CacheSnapshot>::failure(manifest_saved.error);
    }
    for (const auto& sf : staged_sync) {
        if (sf.had_backup) fs::remove(sf.bak, ec);
    }

    CacheSnapshot out{};
    out.root = dest_full;
    out.source_root = latest.source_root.empty() ? latest.root : latest.source_root;
    out.uid = latest.uid;
    out.navmesh_path = dest_full / input_rels.front();
    out.source_navmesh_path = latest.navmesh_path;
    for (std::size_t i = 0; i < input_layers.size(); ++i) {
        out.layer_paths.emplace(input_layers[i], dest_full / input_rels[i + 1]);
    }
    out.missing_layers = latest.missing_layers;
    return Result<CacheSnapshot>::success(std::move(out));
}

} // namespace

std::string build_privileged_sync_tree_command(const fs::path& destination_root,
                                               const fs::path& source_root,
                                               const MapKey& key) {
    if (destination_root.empty() || source_root.empty()) {
        return {};
    }
    const std::string prefix = key.prefix();
    std::ostringstream cmd;
    // 仅同步当前 map 的 .nav/.bin 地形缓存；严禁拷贝 mihoyo_sdk_preference.xml 或执行 chmod -R a+rX / 0644。
    cmd << "D=" << shell_quote(destination_root.string()) << "; S="
        << shell_quote(source_root.string()) << "; "
        << "test -d \"$S/Navmesh\" || exit 3; "
        << "mkdir -p \"$D/Navmesh\" \"$D/BlockTerrainInfo\" || exit 4; "
        << "for f in \"$S\"/Navmesh/Uid_*/navmesh_" << prefix << "_*.nav; do "
        << "[ -f \"$f\" ] && [ ! -L \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
        << "mkdir -p \"$D/Navmesh/$u\" && cp -p -u \"$f\" \"$D/Navmesh/$u/\" || exit 5; "
        << "done; "
        << "for f in \"$S\"/BlockTerrainInfo/Uid_*/" << prefix << "_*.bin; do "
        << "[ -f \"$f\" ] && [ ! -L \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
        << "mkdir -p \"$D/BlockTerrainInfo/$u\" && cp -p -u \"$f\" \"$D/BlockTerrainInfo/$u/\" || exit 6; "
        << "done; "
        << "O=$(stat -c '%u:%g' \"$D\" 2>/dev/null); "
        << "[ -n \"$O\" ] && find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -exec chown \"$O\" {} + 2>/dev/null; "
        << "find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -type d -exec chmod 0700 {} + 2>/dev/null; "
        << "find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -type f -exec chmod 0600 {} + 2>/dev/null; "
        << "true";
    return cmd.str();
}

std::string build_privileged_sync_scene_command(const fs::path& destination_root,
                                                const fs::path& source_root,
                                                int scene) {
    if (destination_root.empty() || source_root.empty()) {
        return {};
    }
    const std::string sc_prefix = std::to_string(scene) + "_";
    std::ostringstream cmd;
    // 仅批量增量同步指定 scene 下 .nav/.bin 地形缓存；严禁拷贝 mihoyo_sdk_preference.xml 或执行 chmod -R a+rX / 0644。
    cmd << "D=" << shell_quote(destination_root.string()) << "; S="
        << shell_quote(source_root.string()) << "; "
        << "test -d \"$S/Navmesh\" || exit 3; "
        << "mkdir -p \"$D/Navmesh\" \"$D/BlockTerrainInfo\" || exit 4; "
        << "for f in \"$S\"/Navmesh/Uid_*/navmesh_" << sc_prefix << "*.nav; do "
        << "[ -f \"$f\" ] && [ ! -L \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
        << "mkdir -p \"$D/Navmesh/$u\" && cp -p -u \"$f\" \"$D/Navmesh/$u/\" || exit 5; "
        << "done; "
        << "for f in \"$S\"/BlockTerrainInfo/Uid_*/" << sc_prefix << "*.bin; do "
        << "[ -f \"$f\" ] && [ ! -L \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
        << "mkdir -p \"$D/BlockTerrainInfo/$u\" && cp -p -u \"$f\" \"$D/BlockTerrainInfo/$u/\" || exit 6; "
        << "done; "
        << "O=$(stat -c '%u:%g' \"$D\" 2>/dev/null); "
        << "[ -n \"$O\" ] && find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -exec chown \"$O\" {} + 2>/dev/null; "
        << "find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -type d -exec chmod 0700 {} + 2>/dev/null; "
        << "find \"$D/Navmesh\" \"$D/BlockTerrainInfo\" ! -type l -type f -exec chmod 0600 {} + 2>/dev/null; "
        << "true";
    return cmd.str();
}

bool finalize_synced_snapshot_manifests(const fs::path& destination_root,
                                        const fs::path& source_root,
                                        const MapKey& key,
                                        std::string_view preferred_uid,
                                        std::string_view android_package) {
    std::error_code ec;
    if (destination_root.empty() ||
        !fs::is_directory(destination_root / "Navmesh", ec) ||
        !fs::is_directory(destination_root / "BlockTerrainInfo", ec)) {
        return false;
    }
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(destination_root, {}, android_package)
                                    : std::string(preferred_uid);
    std::vector<std::string> rejected;
    const std::vector<fs::path> single_root = {destination_root};
    auto sets = select_valid_sets_for_uid(single_root, key, eff_uid, rejected, nullptr);
    if (sets.empty()) return false;
    if (eff_uid.empty() && !has_unique_island_source(sets)) {
        return false;
    }
    return write_snapshot_manifests_for_sets(destination_root, source_root, key, sets);
}

Result<CacheSnapshot> load_synced_snapshot(const fs::path& destination_root,
                                           const MapKey& key,
                                           std::string_view preferred_uid) {
    return load_synced_snapshot_impl(destination_root, key, preferred_uid,
                                     /*allow_retry=*/preferred_uid != "__any__");
}

Result<CacheSnapshot> sync_read_only_snapshot(const fs::path& destination_root,
                                              const MapKey& key,
                                              const fs::path& game_path,
                                              std::string_view android_package,
                                              std::string_view preferred_uid) {
    return sync_read_only_snapshot_impl(destination_root, key, game_path, android_package, preferred_uid);
}

std::vector<MapKey> discover_scene_map_keys(const fs::path& snapshot_root,
                                            int scene,
                                            const fs::path& game_path,
                                            std::string_view android_package,
                                            std::string_view preferred_uid) {
#if defined(__ANDROID__)
    if (!snapshot_root.empty()) {
        std::error_code mk_ec;
        fs::create_directories(snapshot_root, mk_ec);
        (void)privileged_sync_scene_caches(snapshot_root, scene, game_path, android_package);
    }
#endif
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(snapshot_root, game_path, android_package)
                                    : std::string(preferred_uid);
    std::vector<fs::path> roots = collect_candidate_cache_roots(game_path, android_package);
    std::error_code ec;
    if (!snapshot_root.empty() && fs::is_directory(snapshot_root, ec)) {
        roots.push_back(snapshot_root);
    }

    struct KeyRank {
        bool has_active_uid = false;
        std::uint64_t best_ticks = 0;
        std::size_t best_layers = 0;
    };
    std::map<int, KeyRank> found;
    const std::string nav_head = "navmesh_" + std::to_string(scene) + "_";

    auto scan_nav_uid_dir = [&](const fs::path& uid_dir, const std::string& uid, const fs::path& btid_uid_dir) {
        std::error_code it_ec;
        for (const auto& f : fs::directory_iterator(uid_dir, it_ec)) {
            if (it_ec) break;
            if (!f.is_regular_file(it_ec)) continue;
            const std::string fname = f.path().filename().string();
            if (fname.rfind(nav_head, 0) != 0 || fname.size() <= nav_head.size() + 5 ||
                fname.substr(fname.size() - 4) != ".nav") {
                continue;
            }
            const std::size_t us = fname.find('_', nav_head.size());
            if (us == std::string::npos || us <= nav_head.size()) continue;
            const std::string mid_str = fname.substr(nav_head.size(), us - nav_head.size());
            char* endp = nullptr;
            const long map_id_l = std::strtol(mid_str.c_str(), &endp, 10);
            if (endp == nullptr || *endp != '\0' || map_id_l <= 0) continue;
            const int map_id = static_cast<int>(map_id_l);
            const MapKey mk{scene, map_id};
            const std::string pfx = mk.prefix();
            std::size_t layer_cnt = 0;
            std::uint64_t max_ticks = file_mtime_ticks(f.path());
            for (const auto layer : kRequiredLayers) {
                const fs::path lp = btid_uid_dir / (pfx + "_" + std::string(layer) + ".bin");
                if (fs::is_regular_file(lp, it_ec)) {
                    ++layer_cnt;
                    max_ticks = std::max(max_ticks, file_mtime_ticks(lp));
                }
            }
            if (layer_cnt < 6u) continue;
            auto& rk = found[map_id];
            const bool uid_ok = (!eff_uid.empty() && uid == eff_uid);
            if (uid_ok && !rk.has_active_uid) {
                rk.has_active_uid = true;
                rk.best_ticks = max_ticks;
                rk.best_layers = layer_cnt;
            } else if (uid_ok == rk.has_active_uid) {
                if (layer_cnt > rk.best_layers ||
                    (layer_cnt == rk.best_layers && max_ticks > rk.best_ticks)) {
                    rk.best_layers = layer_cnt;
                    rk.best_ticks = max_ticks;
                }
            }
        }
    };

    for (const auto& r : roots) {
        const fs::path nav_root = r / "Navmesh";
        const fs::path btid_root = r / "BlockTerrainInfo";
        if (fs::is_directory(nav_root, ec) && fs::is_directory(btid_root, ec)) {
            for (const auto& uentry : fs::directory_iterator(nav_root, ec)) {
                if (ec) break;
                if (!uentry.is_directory(ec)) continue;
                std::string uid;
                if (!is_uid_dir_name(uentry.path().filename().string(), uid)) continue;
                scan_nav_uid_dir(uentry.path(), uid, btid_root / ("Uid_" + uid));
            }
        }
        // 同时兼容 sync_read_only_snapshot 产出的 <dest>/Uid_xxx/Navmesh 结构
        for (const auto& uentry : fs::directory_iterator(r, ec)) {
            if (ec) break;
            if (!uentry.is_directory(ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(uentry.path().filename().string(), uid)) continue;
            const fs::path sub_nav = uentry.path() / "Navmesh";
            const fs::path sub_btid = uentry.path() / "BlockTerrainInfo";
            if (fs::is_directory(sub_nav, ec) && fs::is_directory(sub_btid, ec)) {
                scan_nav_uid_dir(sub_nav, uid, sub_btid);
            }
        }
    }

    std::vector<std::pair<int, KeyRank>> ranked(found.begin(), found.end());
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.second.has_active_uid != b.second.has_active_uid) {
            return a.second.has_active_uid > b.second.has_active_uid;
        }
        if (a.second.best_layers != b.second.best_layers) {
            return a.second.best_layers > b.second.best_layers;
        }
        if (a.second.best_ticks != b.second.best_ticks) {
            return a.second.best_ticks > b.second.best_ticks;
        }
        return a.first < b.first;
    });

    std::vector<MapKey> keys;
    keys.reserve(ranked.size());
    for (const auto& [mid, rk] : ranked) {
        (void)rk;
        keys.push_back(MapKey{scene, mid});
    }
    return keys;
}

} // namespace petit::nav::bpp
