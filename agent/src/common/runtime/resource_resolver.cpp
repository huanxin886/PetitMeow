#include "petit/resource_resolver.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <system_error>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"

namespace petit {

namespace {

bool file_exists(const std::filesystem::path& p) {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec) && !ec;
}

bool dir_exists(const std::filesystem::path& p) {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(p, ec) && !ec;
}

std::filesystem::path normalize_pi_root(const std::filesystem::path& hint_root) {
    std::error_code ec;
    if (file_exists(hint_root / "interface.json") || dir_exists(hint_root / "resource")) {
        return hint_root;
    }
    if (dir_exists(hint_root / "image") && hint_root.has_parent_path() &&
        (file_exists(hint_root.parent_path() / "interface.json") ||
         dir_exists(hint_root.parent_path() / "resource_1080p"))) {
        return hint_root.parent_path();
    }
    return hint_root;
}

double read_profile_ref_height_if_present(const std::filesystem::path& json_path) {
    if (!file_exists(json_path)) {
        return 0.0;
    }
    std::ifstream ifs(json_path, std::ios::binary);
    if (!ifs.is_open()) {
        return 0.0;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) {
        return 0.0;
    }
    if (const auto* rh = parsed.value.find("ref_height"); rh && rh->is_number() && rh->as_double() > 1.0) {
        return rh->as_double();
    }
    if (const auto* rh2 = parsed.value.find("refHeight"); rh2 && rh2->is_number() && rh2->as_double() > 1.0) {
        return rh2->as_double();
    }
    return 0.0;
}

} // namespace

ResourceResolver::ResourceResolver(std::filesystem::path resource_root,
                                   std::filesystem::path overrides_root)
    : resource_root_(std::move(resource_root)),
      overrides_root_(std::move(overrides_root)) {}

void ResourceResolver::add_overlay_resource_root(std::filesystem::path root) {
    if (root.empty()) {
        return;
    }
    auto norm = root.lexically_normal();
    if (norm == resource_root_.lexically_normal()) {
        return;
    }
    for (const auto& existing : overlay_roots_) {
        if (existing.lexically_normal() == norm) {
            return;
        }
    }
    overlay_roots_.push_back(std::move(norm));
    base_overlay_count_ = overlay_roots_.size();
}

double ResourceResolver::detect_bundle_ref_height(const std::filesystem::path& bundle_root) {
    if (bundle_root.empty()) {
        return 720.0;
    }
    if (const double h = read_profile_ref_height_if_present(bundle_root / "presets" / "default_anchors.json");
        h > 1.0) {
        return h;
    }
    if (const double h2 = read_profile_ref_height_if_present(bundle_root / "presets" / "default.json");
        h2 > 1.0) {
        return h2;
    }
    std::string leaf = bundle_root.filename().string();
    if (leaf.empty() && bundle_root.has_parent_path()) {
        leaf = bundle_root.parent_path().filename().string();
    }
    leaf = common::to_lower_ascii(leaf);
    if (leaf.find("1080") != std::string::npos) {
        return 1080.0;
    }
    return 720.0;
}

ResourceResolver ResourceResolver::from_pi_resource_json(const std::filesystem::path& pi_root,
                                                         std::string_view pi_resource_json,
                                                         std::filesystem::path overrides_root) {
    const std::filesystem::path eff_pi = normalize_pi_root(pi_root);
    std::filesystem::path res_root = eff_pi / "resource";
    if (!dir_exists(res_root) && dir_exists(eff_pi / "image")) {
        res_root = eff_pi;
    }
    if (overrides_root.empty()) {
        overrides_root = eff_pi / "overrides";
    }

    std::vector<std::filesystem::path> declared_bundles;
    if (!pi_resource_json.empty()) {
        auto parsed = parse_json(pi_resource_json);
        if (parsed.ok() && parsed.value.is_object()) {
            auto append_rel = [&](std::string_view raw_p) {
                while (!raw_p.empty() &&
                       (raw_p.front() == ' ' || raw_p.front() == '\t')) {
                    raw_p.remove_prefix(1);
                }
                if (raw_p.rfind("./", 0) == 0 || raw_p.rfind(".\\", 0) == 0) {
                    raw_p.remove_prefix(2);
                }
                if (raw_p.empty()) return;
                const std::filesystem::path rel(raw_p);
                if (rel.is_absolute()) {
                    declared_bundles.push_back(rel.lexically_normal());
                } else if (is_safe_relative(raw_p)) {
                    declared_bundles.push_back((eff_pi / rel).lexically_normal());
                }
            };
            if (const auto* pv = parsed.value.find("path"); pv != nullptr) {
                if (pv->is_string()) {
                    append_rel(pv->as_string());
                } else if (pv->is_array()) {
                    for (const auto& item : pv->as_array()) {
                        if (item.is_string()) {
                            append_rel(item.as_string());
                        }
                    }
                }
            }
        }
    }

    if (!declared_bundles.empty()) {
        res_root = declared_bundles.front();
        ResourceResolver rr(std::move(res_root), std::move(overrides_root));
        for (std::size_t i = 1; i < declared_bundles.size(); ++i) {
            rr.add_overlay_resource_root(std::move(declared_bundles[i]));
        }
        rr.attach_hotfix_layers(eff_pi);
        return rr;
    }
    ResourceResolver rr(std::move(res_root), std::move(overrides_root));
    rr.attach_hotfix_layers(eff_pi);
    return rr;
}

ResourceResolver ResourceResolver::from_environment(const std::filesystem::path& pi_root) {
    std::filesystem::path base_pi = pi_root;
    if (const auto env_pi = common::get_runtime_env("PI_USER_DATA_DIR");
        env_pi.has_value() && !env_pi->empty()) {
        if (dir_exists(std::filesystem::path(*env_pi))) {
            base_pi = std::filesystem::path(*env_pi);
        }
    } else if (const auto env_petit = common::get_runtime_env("PETIT_PI_ROOT");
               env_petit.has_value() && !env_petit->empty()) {
        if (dir_exists(std::filesystem::path(*env_petit))) {
            base_pi = std::filesystem::path(*env_petit);
        }
    }
    const std::filesystem::path eff_pi = normalize_pi_root(base_pi);
    std::filesystem::path ov_root = eff_pi / "overrides";
    if (const auto env_ov = common::get_runtime_env("PETIT_OVERRIDES_DIR");
        env_ov.has_value() && !env_ov->empty()) {
        ov_root = std::filesystem::path(*env_ov);
    }
    const auto env_res = common::get_runtime_env("PI_RESOURCE");
    const std::string_view res_json = env_res.has_value() ? std::string_view(*env_res) : std::string_view{};
    auto rr = from_pi_resource_json(eff_pi, res_json, std::move(ov_root));
    const auto env_hf = common::get_runtime_env("PETIT_HOTFIX_DIR");
    const auto env_hf_hd = common::get_runtime_env("PETIT_HOTFIX_1080P_DIR");
    const auto env_mhf = common::get_runtime_env("PETIT_MODEL_HOTFIX_DIR");
    if ((env_hf.has_value() && !env_hf->empty()) ||
        (env_hf_hd.has_value() && !env_hf_hd->empty()) ||
        (env_mhf.has_value() && !env_mhf->empty())) {
        rr.attach_hotfix_layers(
            eff_pi,
            env_hf.has_value() ? std::string_view(*env_hf) : std::string_view{},
            env_hf_hd.has_value() ? std::string_view(*env_hf_hd) : std::string_view{},
            env_mhf.has_value() ? std::string_view(*env_mhf) : std::string_view{});
    }
    return rr;
}

void ResourceResolver::attach_hotfix_layers(const std::filesystem::path& pi_root,
                                            std::string_view hotfix_dir_override,
                                            std::string_view hotfix_1080p_dir_override,
                                            std::string_view model_hotfix_dir_override) {
    // 幂等重建热更叠加段：先截断上次挂载的热更层，避免默认层残留或自定义 PETIT_HOTFIX_DIR 反超 model-hotfix。
    if (overlay_roots_.size() > base_overlay_count_) {
        overlay_roots_.resize(base_overlay_count_);
    }

    const std::filesystem::path eff_pi = normalize_pi_root(pi_root);
    bool has_1080p_bundle = (detect_bundle_ref_height(resource_root_) >= 1000.0);
    if (!has_1080p_bundle) {
        for (const auto& ov : overlay_roots_) {
            if (detect_bundle_ref_height(ov) >= 1000.0) {
                has_1080p_bundle = true;
                break;
            }
        }
    }

    auto resolve_dir = [&](std::string_view explicit_dir, const std::filesystem::path& default_sub) -> std::filesystem::path {
        if (!explicit_dir.empty()) {
            std::filesystem::path p(explicit_dir);
            if (!p.is_absolute()) {
                if (!is_safe_relative(explicit_dir)) {
                    return {};
                }
                p = eff_pi / p;
            }
            if (dir_exists(p)) {
                return p.lexically_normal();
            }
            return {};
        }
        const auto fallback_dir = (eff_pi / default_sub).lexically_normal();
        return dir_exists(fallback_dir) ? fallback_dir : std::filesystem::path{};
    };

    auto append_hotfix_overlay = [&](const std::filesystem::path& dir) {
        if (dir.empty()) return;
        const auto norm = dir.lexically_normal();
        if (norm == resource_root_.lexically_normal()) return;
        for (const auto& existing : overlay_roots_) {
            if (existing.lexically_normal() == norm) return;
        }
        overlay_roots_.push_back(norm);
    };

    append_hotfix_overlay(resolve_dir(hotfix_dir_override, std::filesystem::path("hotfix") / "resource"));
    if (has_1080p_bundle) {
        append_hotfix_overlay(resolve_dir(hotfix_1080p_dir_override, std::filesystem::path("hotfix") / "resource_1080p"));
    }
    // 独立模型热更层（pi/model-hotfix/）：物理隔离于配置热更，始终位于最高 overlay 层（仅次于 overrides）。
    append_hotfix_overlay(resolve_dir(model_hotfix_dir_override, std::filesystem::path("model-hotfix")));
}

bool ResourceResolver::is_safe_relative(std::string_view rel_path) {
    if (rel_path.empty()) {
        return false;
    }
    const std::filesystem::path p(rel_path);
    if (p.is_absolute() || p.has_root_name() || p.has_root_directory()) {
        return false;
    }
    // 禁止路径穿越跳出 overrides / resource 根目录。
    for (const auto& part : p) {
        if (part == "..") {
            return false;
        }
    }
    return true;
}

std::optional<std::filesystem::path> ResourceResolver::resolve_first(
    const std::filesystem::path& override_sub,
    const std::filesystem::path& resource_sub,
    std::string_view rel_path,
    double* out_ref_height) const {
    if (out_ref_height != nullptr) {
        *out_ref_height = 720.0;
    }
    if (!is_safe_relative(rel_path)) {
        return std::nullopt;
    }
    const std::filesystem::path rel(rel_path);
    if (!overrides_root_.empty()) {
        const auto p = (overrides_root_ / override_sub / rel).lexically_normal();
        if (file_exists(p)) {
            if (out_ref_height != nullptr) {
                const double ov_h = read_profile_ref_height_if_present(overrides_root_ / "profiles" / "default.json");
                *out_ref_height = (ov_h > 1.0) ? ov_h : 720.0;
            }
            return p;
        }
    }
    // 后声明的 overlay bundle（如 resource_1080p）优先级高于基础 resource_root_。
    for (auto it = overlay_roots_.rbegin(); it != overlay_roots_.rend(); ++it) {
        if (it->empty()) continue;
        const auto p = (*it / resource_sub / rel).lexically_normal();
        if (file_exists(p)) {
            if (out_ref_height != nullptr) {
                *out_ref_height = detect_bundle_ref_height(*it);
            }
            return p;
        }
    }
    if (!resource_root_.empty()) {
        const auto p = (resource_root_ / resource_sub / rel).lexically_normal();
        if (file_exists(p)) {
            if (out_ref_height != nullptr) {
                *out_ref_height = detect_bundle_ref_height(resource_root_);
            }
            return p;
        }
    }
    if (!fallback_root_.empty()) {
        const auto p = (fallback_root_ / resource_sub / rel).lexically_normal();
        if (file_exists(p)) {
            if (out_ref_height != nullptr) {
                *out_ref_height = detect_bundle_ref_height(fallback_root_);
            }
            return p;
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> ResourceResolver::resolve_image(std::string_view rel_path) const {
    // 共享契约 #5 + PI 多层叠加：overrides/images/<rel> > resource_1080p/image/<rel> > resource/image/<rel>
    return resolve_first("images", "image", rel_path);
}

double ResourceResolver::resolve_image_scale_factor(std::string_view rel_path) const {
    double ref_h = 720.0;
    const auto p = resolve_first("images", "image", rel_path, &ref_h);
    if (!p.has_value() || !(ref_h > 1.0)) {
        return 1.0;
    }
    return 720.0 / ref_h;
}

std::optional<std::filesystem::path> ResourceResolver::resolve_model(std::string_view rel_path) const {
    return resolve_first("model", "model", rel_path);
}

std::vector<std::filesystem::path> ResourceResolver::model_search_dirs(std::string_view rel_dir) const {
    std::vector<std::filesystem::path> dirs;
    if (!rel_dir.empty() && !is_safe_relative(rel_dir)) {
        return dirs;
    }
    const std::filesystem::path rel(rel_dir);
    auto push_if_dir = [&](const std::filesystem::path& base) {
        if (base.empty()) {
            return;
        }
        const auto dir = rel.empty()
                             ? (base / "model").lexically_normal()
                             : (base / "model" / rel).lexically_normal();
        if (dir_exists(dir)) {
            dirs.push_back(dir);
        }
    };

    push_if_dir(overrides_root_);
    for (auto it = overlay_roots_.rbegin(); it != overlay_roots_.rend(); ++it) {
        push_if_dir(*it);
    }
    push_if_dir(resource_root_);
    push_if_dir(fallback_root_);
    return dirs;
}

std::optional<std::filesystem::path> ResourceResolver::resolve_profile(std::string_view rel_path) const {
    return resolve_first("profiles", "presets", rel_path);
}

std::optional<std::filesystem::path> ResourceResolver::resolve_data(std::string_view rel_path) const {
    return resolve_first("data", "data", rel_path);
}

std::optional<std::filesystem::path> ResourceResolver::resolve_audio(std::string_view rel_path) const {
    return resolve_first("audio", "audio", rel_path);
}

std::vector<std::filesystem::path> ResourceResolver::profile_layer_paths(int width, int height) const {
    std::vector<std::filesystem::path> layers;
    const std::string res_name = std::to_string(width) + "x" + std::to_string(height) + ".json";

    auto push_if_exists = [&](const std::filesystem::path& p) {
        if (file_exists(p)) {
            layers.push_back(p);
        }
    };

    // 优先级从低到高依次叠加，实现增量覆写：fallback -> resource/presets -> overlay_roots/presets -> overrides/profiles。
    if (!fallback_root_.empty()) {
        push_if_exists(fallback_root_ / "presets" / "default_anchors.json");
        push_if_exists(fallback_root_ / "presets" / "default.json");
        push_if_exists(fallback_root_ / "presets" / res_name);
    }
    if (!resource_root_.empty()) {
        push_if_exists(resource_root_ / "presets" / "default_anchors.json");
        push_if_exists(resource_root_ / "presets" / "default.json");
        push_if_exists(resource_root_ / "presets" / res_name);
    }
    for (const auto& ov_bundle : overlay_roots_) {
        if (ov_bundle.empty()) continue;
        push_if_exists(ov_bundle / "presets" / "default_anchors.json");
        push_if_exists(ov_bundle / "presets" / "default.json");
        push_if_exists(ov_bundle / "presets" / res_name);
    }
    if (!overrides_root_.empty()) {
        push_if_exists(overrides_root_ / "profiles" / "default.json");
        push_if_exists(overrides_root_ / "profiles" / res_name);
    }
    return layers;
}

std::vector<std::filesystem::path> ResourceResolver::data_layer_paths(std::string_view rel_path) const {
    std::vector<std::filesystem::path> layers;
    if (!is_safe_relative(rel_path)) {
        return layers;
    }
    const std::filesystem::path rel(rel_path);
    auto push_if_exists = [&](const std::filesystem::path& p) {
        if (file_exists(p)) {
            layers.push_back(p.lexically_normal());
        }
    };
    if (!fallback_root_.empty()) {
        push_if_exists(fallback_root_ / "data" / rel);
    }
    if (!resource_root_.empty()) {
        push_if_exists(resource_root_ / "data" / rel);
    }
    for (const auto& ov_bundle : overlay_roots_) {
        if (ov_bundle.empty()) continue;
        push_if_exists(ov_bundle / "data" / rel);
    }
    if (!overrides_root_.empty()) {
        push_if_exists(overrides_root_ / "data" / rel);
    }
    return layers;
}

} // namespace petit
