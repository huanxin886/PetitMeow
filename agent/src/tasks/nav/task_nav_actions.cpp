#include "nav_action_internal.hpp"
#include "../woodcutting/woodcut_hold.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/io/dir_quota.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace nav {

namespace action_detail {

// 生成无 PII 不透明岛屿日志/METRIC 键，避免日志暴露原始星球名或昵称。
std::string make_opaque_island_tag(std::string_view island_id) {
    std::ostringstream oss;
    oss << "island_" << std::hex << std::setfill('0') << std::setw(16)
        << hash_target_key_fnv1a(island_id);
    return oss.str();
}

std::filesystem::path resolve_optional_voxel_model(const ResourceResolver* resolver) {
    if (resolver == nullptr) return {};
    if (auto p = resolver->resolve_model("detect/nav/voxel_n.onnx"); p.has_value()) return *p;
    if (auto p = resolver->resolve_model("nav/voxel_n.onnx"); p.has_value()) return *p;
    return {};
}

std::string normalize_sweep_mode(std::string_view raw) {
    if (raw == "fixed_grid") return "fixed_grid";
    if (raw == "adaptive_ocean") return "adaptive_ocean";
    return "flat_grid";
}

std::string try_ocr_screen_uid(TaskContext& ctx, const ImageView& frame) {
    if (frame.empty() || frame.width() < 320 || frame.height() < 180) return {};
    try {
        auto ocr_cb = make_name_ocr_cb(ctx);
        if (!ocr_cb) return {};
        const int x0 = (frame.width() * 70) / 100;
        const int y0 = (frame.height() * 90) / 100;
        const Rect roi{x0, y0, frame.width() - x0, frame.height() - y0};
        const std::string raw = ocr_cb(frame, roi);
        if (raw.empty()) return {};
        std::string best_digits;
        std::string cur;
        for (const char ch : raw) {
            if (ch >= '0' && ch <= '9') {
                cur.push_back(ch);
            } else {
                if (cur.size() > best_digits.size()) best_digits = cur;
                cur.clear();
            }
        }
        if (cur.size() > best_digits.size()) best_digits = cur;
        if (best_digits.size() >= 6u && best_digits.size() <= 14u) return best_digits;
    } catch (...) {
    }
    return {};
}

void save_scanned_debug_tiles(TaskContext& ctx,
                              const std::filesystem::path& island_dir,
                              const detail::SweepCaptureResult& sweep,
                              std::string_view sweep_mode) {
    try {
        const std::filesystem::path dbg_dir = island_dir / "debug_tiles";
        std::error_code ec;
        std::filesystem::create_directories(dbg_dir, ec);
        if (ec) {
            petit::detail::emit_warn(ctx, "Debug 分段图目录创建失败：" + dbg_dir.string());
            return;
        }
        for (std::filesystem::directory_iterator it(
                 dbg_dir, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            std::error_code item_ec;
            const auto st = it->symlink_status(item_ec);
            if (item_ec || std::filesystem::is_symlink(st) ||
                !std::filesystem::is_regular_file(st)) {
                continue;
            }
            const auto u8 = it->path().filename().u8string();
            const std::string fn(reinterpret_cast<const char*>(u8.data()), u8.size());
            if (fn.rfind("tile_", 0) == 0 && fn.size() > 4 && fn.substr(fn.size() - 4) == ".png") {
                std::error_code rm_ec;
                std::filesystem::remove(it->path(), rm_ec);
            }
        }
        if (!sweep.center_frame.empty()) {
            // 仅克隆副本双区涂黑 UID 落盘，保留下游拼接/定位所需原帧不变。
            Image masked_center = Image::from_view(sweep.center_frame.view());
            if (petit::common::mask_diagnostic_uid_regions(masked_center)) {
                (void)save_png_file(dbg_dir / "center_frame.png", masked_center.view());
            }
        }
        JsonValue manifest = JsonValue::object();
        manifest.set("sweep_mode", std::string(sweep_mode));
        manifest.set("eff_rows", sweep.eff_rows);
        manifest.set("eff_cols", sweep.eff_cols);
        manifest.set("expanded_tiles", sweep.expanded_tiles);
        manifest.set("south_stop_reason", sweep.south_stop_reason);
        manifest.set("tile_count", static_cast<int>(sweep.tiles.size()));
        JsonValue arr = JsonValue::array();
        int saved_cnt = 0;
        for (std::size_t i = 0; i < sweep.tiles.size(); ++i) {
            const auto& t = sweep.tiles[i];
            char fn[64];
            std::snprintf(fn, sizeof(fn), "tile_%03zu_r%02d_c%02d.png", i, t.grid_row, t.grid_col);
            if (!t.bgr.empty()) {
                Image masked_tile = Image::from_view(t.bgr.view());
                if (petit::common::mask_diagnostic_uid_regions(masked_tile) &&
                    save_png_file(dbg_dir / fn, masked_tile.view()).ok()) {
                    ++saved_cnt;
                }
            }
            JsonValue item = JsonValue::object();
            item.set("index", static_cast<int>(i));
            item.set("row", t.grid_row);
            item.set("col", t.grid_col);
            item.set("width", t.bgr.width());
            item.set("height", t.bgr.height());
            item.set("file", std::string(fn));
            if (t.has_measured_pos) {
                item.set("measured_x_px", t.measured_x_px);
                item.set("measured_y_px", t.measured_y_px);
            }
            arr.push_back(std::move(item));
        }
        manifest.set("tiles", std::move(arr));
        (void)petit::common::write_file_atomic(dbg_dir / "tiles_manifest.json", manifest.dump());
        petit::common::DirQuotaOptions quota{};
        quota.max_total_bytes = 64ull * 1024ull * 1024ull;
        quota.allowed_suffixes = {".png", ".json"};
        (void)petit::common::prune_directory_quota(dbg_dir, quota);
        petit::detail::emit_info(ctx, "Debug 已保存原始扫描分段图 " + std::to_string(saved_cnt) +
                                          " 张至 debug_tiles/");
    } catch (const std::exception& e) {
        petit::detail::emit_warn(ctx, std::string("保存 Debug 分段图异常：") + e.what());
    } catch (...) {
        petit::detail::emit_warn(ctx, "保存 Debug 分段图未知异常");
    }
}

void cleanup_stale_debug_tiles(const std::filesystem::path& island_dir, TaskContext* ctx) {
    if (island_dir.empty()) {
        return;
    }
    try {
        const std::filesystem::path dbg_dir = island_dir / "debug_tiles";
        std::error_code ec;
        if (!std::filesystem::is_directory(dbg_dir, ec) || ec) {
            if (ec && ctx != nullptr) {
                petit::detail::emit_warn(*ctx, "检查 debug_tiles 目录失败：" + ec.message());
            }
            return;
        }
        auto ends_with_icase = [](std::string_view text, std::string_view suffix) noexcept {
            if (text.size() < suffix.size()) {
                return false;
            }
            const std::size_t off = text.size() - suffix.size();
            for (std::size_t i = 0; i < suffix.size(); ++i) {
                const auto a = static_cast<unsigned char>(text[off + i]);
                const auto b = static_cast<unsigned char>(suffix[i]);
                if (std::tolower(a) != std::tolower(b)) {
                    return false;
                }
            }
            return true;
        };
        std::size_t failed_removals = 0;
        for (std::filesystem::directory_iterator it(
                 dbg_dir, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             !ec && it != end; it.increment(ec)) {
            std::error_code item_ec;
            const auto st = it->symlink_status(item_ec);
            if (item_ec) {
                ++failed_removals;
                continue;
            }
            if (std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
                continue;
            }
            const auto u8 = it->path().filename().u8string();
            const std::string fname(reinterpret_cast<const char*>(u8.data()), u8.size());
            if (!ends_with_icase(fname, ".png") && !ends_with_icase(fname, ".json")) {
                continue;
            }
            std::error_code rm_ec;
            (void)std::filesystem::remove(it->path(), rm_ec);
            if (rm_ec) {
                ++failed_removals;
            }
        }
        if ((ec || failed_removals > 0) && ctx != nullptr) {
            petit::detail::emit_warn(
                *ctx, "清理残留 debug_tiles 存在失败项（failed=" +
                          std::to_string(failed_removals) +
                          (ec ? ", iter_err=" + ec.message() : "") + "）");
        }
    } catch (const std::exception& e) {
        if (ctx != nullptr) {
            petit::detail::emit_warn(*ctx, std::string("清理残留 debug_tiles 异常：") + e.what());
        }
    } catch (...) {
        if (ctx != nullptr) {
            petit::detail::emit_warn(*ctx, "清理残留 debug_tiles 未知异常");
        }
    }
}


// 判定岛屿目录是否已存在任意视觉建图产物（用于纯 B 档保护，防止覆盖 A / A+B 视觉岛缓存）。
bool has_visual_artifacts(const std::filesystem::path& dir) {
    std::error_code ec;
    for (const char* name : {"pano_rect.png", "objects.json", "center_thumb.png"}) {
        if (std::filesystem::exists(dir / name, ec) || ec) return true;
    }
    return false;
}

} // namespace action_detail

std::string normalize_android_package_name(std::string_view raw_package) {
    auto trim = [](std::string_view sv) -> std::string_view {
        std::size_t b = 0;
        while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b])) != 0) ++b;
        std::size_t e = sv.size();
        while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
        return sv.substr(b, e - b);
    };
    std::string_view sv = trim(raw_package);
    if (const std::size_t slash = sv.find('/'); slash != std::string_view::npos) {
        sv = trim(sv.substr(0, slash));
    }
    return std::string(sv);
}

namespace {

int score_package_cache_presence(const std::string& pkg,
                                 const std::filesystem::path& game_cache_root,
                                 const std::vector<std::filesystem::path>& probe_storage_roots) {
    namespace fs = std::filesystem;
    std::error_code ec;
    int best = 0;
    auto check_files_dir = [&](const fs::path& files_dir) {
        if (files_dir.empty()) return;
        if (fs::is_directory(files_dir / "Navmesh", ec) ||
            fs::is_directory(files_dir / "BlockTerrainInfo", ec)) {
            best = std::max(best, 2);
            return;
        }
        if (fs::is_directory(files_dir, ec)) {
            best = std::max(best, 1);
        }
    };
    auto check_prefs_xml = [&](const fs::path& xml_path) {
        if (!xml_path.empty() && fs::is_regular_file(xml_path, ec)) {
            best = std::max(best, 1);
        }
    };

    if (!game_cache_root.empty()) {
        const std::string raw = game_cache_root.generic_string();
        if (raw.find("/" + pkg + "/") != std::string::npos ||
            (raw.size() >= pkg.size() && raw.compare(raw.size() - pkg.size(), pkg.size(), pkg) == 0)) {
            best = std::max(best, 2);
        }
    }

    if (!probe_storage_roots.empty()) {
        for (const auto& root : probe_storage_roots) {
            if (root.empty()) continue;
            check_files_dir(root / "Android" / "data" / pkg / "files");
            check_files_dir(root / "data" / "data" / pkg / "files");
            check_files_dir(root / "data" / "user" / "0" / pkg / "files");
            check_prefs_xml(root / "data" / "data" / pkg / "shared_prefs" / "mihoyo_sdk_preference.xml");
            check_prefs_xml(root / "data" / "user" / "0" / pkg / "shared_prefs" / "mihoyo_sdk_preference.xml");
        }
    } else {
        const int game_uid = bpp::resolve_game_user_id();
        const std::string uid_s = std::to_string(game_uid);
        check_files_dir(fs::path("/storage/emulated/" + uid_s + "/Android/data/" + pkg + "/files"));
        check_files_dir(fs::path("/data/media/" + uid_s + "/Android/data/" + pkg + "/files"));
        check_files_dir(fs::path("/data/user/" + uid_s + "/" + pkg + "/files"));
        check_files_dir(fs::path("/data/user_de/" + uid_s + "/" + pkg + "/files"));
        check_prefs_xml(fs::path("/data/user/" + uid_s + "/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml"));
        if (game_uid == 0) {
            check_files_dir(fs::path("/sdcard/Android/data/" + pkg + "/files"));
            check_files_dir(fs::path("/data/data/" + pkg + "/files"));
            check_prefs_xml(fs::path("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml"));
        }
    }
    return best;
}

} // namespace

std::vector<std::string> build_bpp_candidate_packages(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root,
    const std::vector<std::filesystem::path>& probe_storage_roots) {
    const std::string normalized = normalize_android_package_name(configured_package);
    if (!normalized.empty()) {
        return {normalized};
    }

    // 配置包名为空时，优先消费特权进程动态探测注入的 PETIT_GAME_PACKAGE（经安全包名校验），
    // 再按目录存在度回落原有三服包名作为兜底。
    std::string env_pkg;
    if (const auto raw_env = common::get_runtime_env("PETIT_GAME_PACKAGE");
        raw_env.has_value() && !raw_env->empty()) {
        const std::string cand = normalize_android_package_name(*raw_env);
        if (bpp::is_valid_android_package_name(cand)) {
            env_pkg = cand;
        }
    }

    static constexpr std::array<std::string_view, 3> kDefaultOrder = {
        kOfficialGamePackage,
        kBilibiliGamePackage,
        kGlobalGamePackage,
    };
    std::vector<std::pair<int, std::string>> scored;
    scored.reserve(kDefaultOrder.size());
    for (const std::string_view pkg_sv : kDefaultOrder) {
        std::string pkg(pkg_sv);
        const int score = score_package_cache_presence(pkg, game_cache_root, probe_storage_roots);
        scored.emplace_back(score, std::move(pkg));
    }
    std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    std::vector<std::string> out;
    out.reserve(scored.size() + (env_pkg.empty() ? 0u : 1u));
    if (!env_pkg.empty()) {
        out.push_back(env_pkg);
    }
    for (auto& [score, pkg] : scored) {
        (void)score;
        if (!env_pkg.empty() && pkg == env_pkg) continue;
        out.push_back(std::move(pkg));
    }
    return out;
}

std::string resolve_bpp_target_package(
    std::string_view configured_package,
    const std::filesystem::path& game_cache_root,
    const std::vector<std::filesystem::path>& probe_storage_roots) {
    const auto candidates = build_bpp_candidate_packages(configured_package, game_cache_root, probe_storage_roots);
    return candidates.empty() ? std::string(kOfficialGamePackage) : candidates.front();
}

IslandMapInitConfig IslandMapInitConfig::from_json(std::string_view json_text) {
    IslandMapInitConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return c;
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("grid_cols")) c.grid_cols = std::clamp(f->as_int(c.grid_cols), 1, 10);
    if (const auto* f = o.find("grid_rows")) c.grid_rows = std::clamp(f->as_int(c.grid_rows), 1, 12);
    if (const auto* f = o.find("overlap_ratio")) {
        c.overlap_ratio = std::clamp(f->as_double(c.overlap_ratio), 0.35, 0.80);
    }
    if (const auto* f = o.find("top_inset_ratio")) {
        c.top_inset_ratio = std::clamp(f->as_double(c.top_inset_ratio), 0.0, 0.25);
    }
    if (const auto* f = o.find("tile_size_px")) {
        c.tile_size_px = std::clamp(f->as_double(c.tile_size_px), 8.0, 256.0);
    }
    if (const auto* f = o.find("preserve_overrides")) c.preserve_overrides = f->as_bool(c.preserve_overrides);
    if (const auto* f = o.find("run_auto_calibration")) {
        c.run_auto_calibration = f->as_bool(c.run_auto_calibration);
    }
    if (const auto* f = o.find("assume_min_zoom")) c.assume_min_zoom = f->as_bool(c.assume_min_zoom);
    if (const auto* f = o.find("manual_zoom_grace_s")) {
        c.manual_zoom_grace_s = std::clamp(f->as_double(c.manual_zoom_grace_s), 0.0, 30.0);
    }
    if (const auto* f = o.find("fallback_island_name"); f && f->is_string() && !f->as_string().empty()) {
        c.fallback_island_name = f->as_string();
    }
    if (const auto* f = o.find("sweep_mode"); f && f->is_string()) {
        c.sweep_mode = action_detail::normalize_sweep_mode(f->as_string());
    }
    if (const auto* f = o.find("use_spherical_unwarp")) {
        c.use_spherical_unwarp = f->as_bool(c.use_spherical_unwarp);
    }
    if (const auto* f = o.find("allow_game_cache_read")) {
        if (f->is_bool()) {
            c.allow_game_cache_read = f->as_bool(c.allow_game_cache_read);
        } else if (f->is_string()) {
            const std::string low = common::to_lower_ascii(common::trim_ascii(f->as_string()));
            if (low == "on" || low == "true" || low == "1" || low == "yes") {
                c.allow_game_cache_read = true;
            } else if (low == "off" || low == "false" || low == "0" || low == "no") {
                c.allow_game_cache_read = false;
            }
        }
    }
    if (const auto* f = o.find("use_game_cache_terrain")) {
        c.use_game_cache_terrain = f->as_bool(c.use_game_cache_terrain);
    }
    // terrain_source 优先于 use_game_cache_terrain：界面只暴露一个档位选择，
    // 避免「勾了开关但选的还是 A」这类矛盾配置；未知档位自动无视保持默认。
    if (const auto* f = o.find("terrain_source"); f && f->is_string()) {
        const std::string& src = f->as_string();
        if (src == "a_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = false;
        } else if (src == "a_plus_b" || src == "b_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = true;
        }
    }
    // PR #1927 合规硬上限：全局 AllowGameCacheRead 关闭时强制禁止读取游戏本地缓存地形。
    c.use_game_cache_terrain =
        resolve_game_cache_read_enabled(c.allow_game_cache_read, c.use_game_cache_terrain);
    if (const auto* f = o.find("game_cache_root"); f && f->is_string()) {
        c.game_cache_root = f->as_string();
    }
    if (const auto* f = o.find("game_cache_scene")) {
        c.game_cache_scene = f->as_int(c.game_cache_scene);
    }
    if (const auto* f = o.find("game_cache_map_id")) {
        c.game_cache_map_id = f->as_int(c.game_cache_map_id);
    }
    if (const auto* f = o.find("game_cache_cell_px")) {
        c.game_cache_cell_px = std::clamp(f->as_int(c.game_cache_cell_px), 8, 128);
    }
    if (const auto* f = o.find("save_debug_tiles")) {
        c.save_debug_tiles = f->as_bool(c.save_debug_tiles);
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

IslandMapUpdateConfig IslandMapUpdateConfig::from_json(std::string_view json_text) {
    IslandMapUpdateConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return c;
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("island_id"); f && f->is_string()) c.island_id = f->as_string();
    if (const auto* f = o.find("grid_cols")) c.grid_cols = std::clamp(f->as_int(c.grid_cols), 1, 10);
    if (const auto* f = o.find("grid_rows")) c.grid_rows = std::clamp(f->as_int(c.grid_rows), 1, 12);
    if (const auto* f = o.find("overlap_ratio")) {
        c.overlap_ratio = std::clamp(f->as_double(c.overlap_ratio), 0.35, 0.80);
    }
    if (const auto* f = o.find("top_inset_ratio")) {
        c.top_inset_ratio = std::clamp(f->as_double(c.top_inset_ratio), 0.0, 0.25);
    }
    if (const auto* f = o.find("tile_size_px")) {
        c.tile_size_px = std::clamp(f->as_double(c.tile_size_px), 8.0, 256.0);
    }
    if (const auto* f = o.find("fruit_match_radius_tiles")) {
        c.fruit_match_radius_tiles = std::clamp(f->as_double(c.fruit_match_radius_tiles), 0.1, 2.0);
    }
    if (const auto* f = o.find("assume_min_zoom")) c.assume_min_zoom = f->as_bool(c.assume_min_zoom);
    if (const auto* f = o.find("manual_zoom_grace_s")) {
        c.manual_zoom_grace_s = std::clamp(f->as_double(c.manual_zoom_grace_s), 0.0, 30.0);
    }
    if (const auto* f = o.find("sweep_mode"); f && f->is_string()) {
        c.sweep_mode = action_detail::normalize_sweep_mode(f->as_string());
    }
    if (const auto* f = o.find("use_spherical_unwarp")) {
        c.use_spherical_unwarp = f->as_bool(c.use_spherical_unwarp);
    }
    if (const auto* f = o.find("allow_game_cache_read")) {
        if (f->is_bool()) {
            c.allow_game_cache_read = f->as_bool(c.allow_game_cache_read);
        } else if (f->is_string()) {
            const std::string low = common::to_lower_ascii(common::trim_ascii(f->as_string()));
            if (low == "on" || low == "true" || low == "1" || low == "yes") {
                c.allow_game_cache_read = true;
            } else if (low == "off" || low == "false" || low == "0" || low == "no") {
                c.allow_game_cache_read = false;
            }
        }
    }
    if (const auto* f = o.find("use_game_cache_terrain")) {
        c.use_game_cache_terrain = f->as_bool(c.use_game_cache_terrain);
    }
    if (const auto* f = o.find("terrain_source"); f && f->is_string()) {
        const std::string& src = f->as_string();
        if (src == "a_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = false;
        } else if (src == "a_plus_b" || src == "b_only") {
            c.terrain_source = src;
            c.use_game_cache_terrain = true;
        }
    }
    // PR #1927 合规硬上限：全局 AllowGameCacheRead 关闭时强制禁止读取游戏本地缓存地形。
    c.use_game_cache_terrain =
        resolve_game_cache_read_enabled(c.allow_game_cache_read, c.use_game_cache_terrain);
    if (const auto* f = o.find("game_cache_root"); f && f->is_string()) {
        c.game_cache_root = f->as_string();
    }
    if (const auto* f = o.find("game_cache_scene")) {
        c.game_cache_scene = f->as_int(c.game_cache_scene);
    }
    if (const auto* f = o.find("game_cache_map_id")) {
        c.game_cache_map_id = f->as_int(c.game_cache_map_id);
    }
    if (const auto* f = o.find("game_cache_cell_px")) {
        c.game_cache_cell_px = std::clamp(f->as_int(c.game_cache_cell_px), 8, 128);
    }
    if (const auto* f = o.find("save_debug_tiles")) {
        c.save_debug_tiles = f->as_bool(c.save_debug_tiles);
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

AutoWoodcuttingConfig AutoWoodcuttingConfig::from_json(std::string_view json_text) {
    AutoWoodcuttingConfig c{};
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        c.valid = false;
        return c;
    }
    const auto& o = parsed.value;
    if (const auto* f = o.find("pi_root"); f && f->is_string()) c.pi_root = f->as_string();
    if (const auto* f = o.find("island_id"); f && f->is_string()) c.island_id = f->as_string();
    if (const auto* f = o.find("map_nav_to_start"); f && f->is_bool()) c.map_nav_to_start = f->as_bool();
    if (const auto* f = o.find("init_start_point"); f && f->is_bool()) c.init_start_point = f->as_bool();
    if (const auto* f = o.find("map_checkpoint_density")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            const std::string& d = f->as_string();
            if (d == "low" || d == "medium" || d == "high") {
                c.map_checkpoint_density = d;
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("map_nav_timeout_s")) {
        if (!f->is_number()) {
            c.valid = false;
        } else {
            const double t = f->as_double(90.0);
            if (!std::isfinite(t) || t < 15.0 || t > 600.0) {
                c.valid = false;
            } else {
                c.map_nav_timeout_s = t;
            }
        }
    }
    if (const auto* f = o.find("species_mode")) c.species_mode = f->as_string_or("");
    if (const auto* f = o.find("route_style")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string rs = f->as_string();
            std::transform(rs.begin(), rs.end(), rs.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (rs == "white_line" || rs == "low_angle_backward" || rs == "orchard_select") {
                c.route_style = std::move(rs);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_code")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            c.orchard_code = f->as_string();
            const bool has_non_ws = std::any_of(
                c.orchard_code.begin(), c.orchard_code.end(), [](unsigned char ch) {
                    return !std::isspace(ch);
                });
            if (has_non_ws && !nav::OrchardSelection::parse(c.orchard_code).has_value()) {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_heading")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string oh = f->as_string();
            std::transform(oh.begin(), oh.end(), oh.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (oh == "north" || oh == "south") {
                c.orchard_heading = std::move(oh);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("orchard_fast")) {
        if (f->is_bool()) {
            c.orchard_fast = f->as_bool();
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("line_walk")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string lw = f->as_string();
            std::transform(lw.begin(), lw.end(), lw.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (lw == "forward" || lw == "side") {
                c.line_walk = std::move(lw);
            } else {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("tree_side")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string ts = f->as_string();
            std::transform(ts.begin(), ts.end(), ts.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (ts == "left" || ts == "right") {
                c.tree_side = std::move(ts);
            } else if (!(ts.empty() && c.line_walk != "side")) {
                c.valid = false;
            }
        }
    }
    if (const auto* f = o.find("low_angle_pitch_u")) {
        std::optional<double> parsed_u;
        if (f->is_number()) {
            parsed_u = normalize_low_angle_pitch_u(f->as_double(-1.0));
        } else if (f->is_string()) {
            parsed_u = parse_low_angle_pitch_u(f->as_string());
        }
        if (parsed_u.has_value()) {
            c.low_angle_pitch_u = *parsed_u;
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("line_detector")) {
        if (!f->is_string()) {
            c.valid = false;
        } else {
            std::string det = f->as_string();
            std::transform(det.begin(), det.end(), det.begin(), [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });
            if (det == "cv" || det == "ai") {
                c.line_detector = std::move(det);
            } else {
                c.valid = false;
            }
        }
    }
    auto parse_hhmm = [](const std::string& s) -> int {
        std::size_t a = 0;
        while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
        std::size_t b = s.size();
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
        const std::string t = s.substr(a, b - a);
        const std::size_t colon = t.find(':');
        if (colon == std::string::npos || colon == 0 || colon > 2 || t.size() - colon - 1 != 2) {
            return -1;
        }
        auto all_digits = [](std::string_view sv) {
            for (char ch : sv) {
                if (ch < '0' || ch > '9') return false;
            }
            return !sv.empty();
        };
        const std::string_view hs(t.data(), colon);
        const std::string_view ms(t.data() + colon + 1, 2);
        if (!all_digits(hs) || !all_digits(ms)) return -1;
        const int h = std::stoi(std::string(hs));
        const int m = std::stoi(std::string(ms));
        return (h >= 0 && h < 24 && m >= 0 && m < 60) ? (60 * h + m) : -1;
    };
    const bool sun_hours_applicable = !(c.route_style == "white_line" && c.line_walk == "side");
    if (const auto* f = o.find("sun_hours"); f && sun_hours_applicable) {
        c.valid = c.valid && f->is_string() &&
                  petit::common::parse_sun_hours_hhmm(f->as_string(), c.sunrise, c.sunset);
    }
    if (const auto* f = o.find("sunrise"); f && f->is_string() && sun_hours_applicable) {
        const int sr = parse_hhmm(f->as_string());
        if (sr >= 0) {
            c.sunrise = sr;
        } else {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("sunset"); f && f->is_string() && sun_hours_applicable) {
        const int ss = parse_hhmm(f->as_string());
        if (ss >= 0) {
            c.sunset = ss;
        } else {
            c.valid = false;
        }
    }
    if (sun_hours_applicable && c.sunrise == c.sunset) {
        c.valid = false;
    }
    if (const auto* f = o.find("max_trees")) c.max_trees = std::clamp(f->as_int(c.max_trees), 0, 500);
    if (const auto* f = o.find("hits_per_tree")) {
        c.hits_per_tree = std::clamp(f->as_int(c.hits_per_tree), 1, 8);
    }
    if (const auto* f = o.find("chop_mode")) {
        if (!f->is_string() || !parse_chop_mode(f->as_string(), c.chop_mode)) {
            c.valid = false;
        }
    }
    if (const auto* f = o.find("hold_chop_seconds")) {
        double sec = -1.0;
        bool parsed_sec = false;
        if (f->is_number()) {
            sec = f->as_double(-1.0);
            parsed_sec = true;
        } else if (f->is_string()) {
            const std::string& raw = f->as_string();
            try {
                std::size_t pos = 0;
                sec = std::stod(raw, &pos);
                while (pos < raw.size() && std::isspace(static_cast<unsigned char>(raw[pos]))) {
                    ++pos;
                }
                parsed_sec = (pos == raw.size());
            } catch (...) {
                parsed_sec = false;
            }
        }
        if (!parsed_sec || !is_valid_hold_chop_seconds(sec)) {
            c.valid = false;
        } else {
            c.hold_chop_seconds = sec;
        }
    }
    if (const auto* f = o.find("auto_pickup")) c.auto_pickup = f->as_bool(c.auto_pickup);
    if (const auto* f = o.find("pickup_on_move")) c.pickup_on_move = f->as_bool(c.pickup_on_move);
    if (const auto* f = o.find("auto_eat")) c.auto_eat = f->as_bool(c.auto_eat);
    if (const auto* f = o.find("nav_timeout_per_tree_s")) {
        c.nav_timeout_per_tree_s = std::clamp(f->as_double(c.nav_timeout_per_tree_s), 5.0, 180.0);
    }
    if (const auto* f = o.find("max_total_minutes")) {
        c.max_total_minutes = std::clamp(f->as_double(c.max_total_minutes), 0.1, 360.0);
    }
    if (const auto* f = o.find("custom_stop"); f && f->is_bool()) {
        c.custom_stop = f->as_bool();
    }
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* f = o.find("custom_target_trees")) {
        c.custom_target_trees = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 999);
    }
    if (const auto* f = o.find("custom_max_duration_minutes")) {
        c.custom_max_duration_minutes = std::clamp(parse_non_neg_double(f), 0.0, 1440.0);
    }
    if (const auto* f = o.find("max_steps")) {
        c.max_steps = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 9999);
    }
    if (const auto* f = o.find("max_steps_without_tree")) {
        c.max_steps_without_tree = std::clamp(
            static_cast<int>(std::lround(parse_non_neg_double(f))),
            AutoWoodcuttingConfig::kMinStepsWithoutTree,
            9999);
    }
    if (const auto* f = o.find("custom_max_steps")) {
        c.custom_max_steps = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(f))), 0, 9999);
    }
    if (const auto* f = o.find("auto_jump"); f && f->is_bool()) {
        c.auto_jump = f->as_bool();
    }
    if (const auto* f = o.find("package"); f && f->is_string()) {
        c.package = normalize_android_package_name(f->as_string());
    }
    return c;
}

} // namespace nav

std::string nav_probe_detect_json(const ImageView& img, const std::string& mode) {
    using namespace nav;
    using namespace nav::action_detail;
    JsonValue root = JsonValue::object();
    if (img.empty()) {
        root.set("ok", false);
        root.set("error", "empty image");
        return root.dump();
    }
    root.set("ok", true);
    root.set("mode", mode);
    root.set("width", img.width());
    root.set("height", img.height());

    const bool want_all = (mode.empty() || mode == "all");
    if (want_all || mode == "dhash") {
        root.set("dhash64", dhash64_to_hex(compute_dhash64(img)));
    }
    if (want_all || mode == "arrow") {
        const auto arrows = detect_all_map_player_arrows(img);
        JsonValue arr = JsonValue::array();
        for (const auto& a : arrows) {
            JsonValue item = JsonValue::object();
            item.set("cx", a.centroid_px.x);
            item.set("cy", a.centroid_px.y);
            item.set("foot_x", a.foot_px.x);
            item.set("foot_y", a.foot_px.y);
            item.set("yaw_deg", a.yaw_deg);
            item.set("confidence", a.confidence);
            item.set("area_px", a.area_px);
            arr.push_back(std::move(item));
        }
        root.set("arrows", std::move(arr));
    }
    if (want_all || mode == "objects") {
        IslandMeta meta{};
        meta.tile_size_px = 32.0;
        meta.pano_w = img.width();
        meta.pano_h = img.height();
        std::error_code cwd_ec;
        const auto cwd = std::filesystem::current_path(cwd_ec);
        const auto env_resolver = ResourceResolver::from_environment(
            cwd_ec ? std::filesystem::path(".") : cwd);
        const auto det = make_voxel_object_detector(resolve_optional_voxel_model(&env_resolver));
        const auto r = det.detect(img, meta);
        if (r.ok()) {
            JsonValue oarr = JsonValue::array();
            for (const auto& o : r.value.objects) {
                JsonValue item = JsonValue::object();
                item.set("id", o.id);
                item.set("species", o.species);
                item.set("has_fruit_now", o.has_fruit_now);
                item.set("x", o.x);
                item.set("y", o.y);
                item.set("dot_count", o.dot_count);
                item.set("confidence", o.confidence);
                oarr.push_back(std::move(item));
            }
            root.set("objects", std::move(oarr));
            root.set("grid_w", r.value.grid.width);
            root.set("grid_h", r.value.grid.height);
        } else {
            root.set("ok", false);
            root.set("error", r.error);
        }
    }
    return root.dump();
}

} // namespace petit
