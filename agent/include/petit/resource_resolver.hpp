#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace petit {

// 多层资源路径解析器（遵循共享契约 #5 与 PI v2 多路径叠加约定）：
// - overrides/images/<rel> > overlay_roots/image/<rel> (如 resource_1080p) > resource/image/<rel>
// - overrides/model/<rel>  > overlay_roots/model/<rel> > resource/model/<rel>
// - overrides/profiles/<rel> > overlay_roots/presets/<rel> > resource/presets/<rel>
class ResourceResolver {
public:
    ResourceResolver() = default;
    ResourceResolver(std::filesystem::path resource_root, std::filesystem::path overrides_root);

    // 根据工作目录 piRoot 与环境变量 PI_RESOURCE / PI_USER_DATA_DIR / PETIT_OVERRIDES_DIR 自动构造。
    static ResourceResolver from_environment(const std::filesystem::path& pi_root);
    // 按显式 PI_RESOURCE JSON（如 {"name":"hd_1080p","path":["./resource","./resource_1080p"]}）构造多层解析器。
    static ResourceResolver from_pi_resource_json(const std::filesystem::path& pi_root,
                                                  std::string_view pi_resource_json,
                                                  std::filesystem::path overrides_root = {});

    const std::filesystem::path& resource_root() const { return resource_root_; }
    const std::filesystem::path& overrides_root() const { return overrides_root_; }
    const std::vector<std::filesystem::path>& overlay_resource_roots() const { return overlay_roots_; }

    // 追加一层高优先级资源包（后追加的包优先级更高，仅次于 overrides_root_）。
    void add_overlay_resource_root(std::filesystem::path root);

    // 额外只读兜底层（例如测试夹具或内置默认资源），优先级最低。
    void set_fallback_resource_root(std::filesystem::path root) { fallback_root_ = std::move(root); }

    std::optional<std::filesystem::path> resolve_image(std::string_view rel_path) const;
    // 返回被命中的模板图相对 720P 基准的归一化缩放系数（720P 层返回 1.0，1080P 层返回 720/1080=2/3），
    // 使模板匹配器在 1920x1080 (mapper.scale()=1.5) 下以 1.5*(2/3)=1.0 原生无损采样。
    double resolve_image_scale_factor(std::string_view rel_path) const;
    std::optional<std::filesystem::path> resolve_model(std::string_view rel_path) const;
    // 按优先级从高到低返回已存在的模型子目录：overrides/model/<rel_dir> > overlay_roots/model/<rel_dir> > resource/model/<rel_dir> > fallback/model/<rel_dir>。
    std::vector<std::filesystem::path> model_search_dirs(std::string_view rel_dir) const;
    std::optional<std::filesystem::path> resolve_profile(std::string_view rel_path) const;
    std::optional<std::filesystem::path> resolve_data(std::string_view rel_path) const;
    std::optional<std::filesystem::path> resolve_audio(std::string_view rel_path) const;

    // 按从低到高优先级返回所有已存在的 profile 文件路径，用于增量 merge。
    std::vector<std::filesystem::path> profile_layer_paths(int width, int height) const;

    // 按从低到高优先级返回所有已存在的 data/<rel_path> 路径（fallback -> resource -> overlay_roots/hotfix -> overrides），
    // 供 H2 TaskProfileLoader 执行逐层 JSON 深度合并。
    std::vector<std::filesystem::path> data_layer_paths(std::string_view rel_path) const;

    // 按显式环境变量或默认 pi_root/{hotfix/{resource,resource_1080p}, model-hotfix} 挂载独立热更叠加层（高于内置，低于 overrides）。
    void attach_hotfix_layers(const std::filesystem::path& pi_root,
                              std::string_view hotfix_dir_override = {},
                              std::string_view hotfix_1080p_dir_override = {},
                              std::string_view model_hotfix_dir_override = {});

private:
    static bool is_safe_relative(std::string_view rel_path);
    static double detect_bundle_ref_height(const std::filesystem::path& bundle_root);
    std::optional<std::filesystem::path> resolve_first(const std::filesystem::path& override_sub,
                                                       const std::filesystem::path& resource_sub,
                                                       std::string_view rel_path,
                                                       double* out_ref_height = nullptr) const;

    std::filesystem::path resource_root_;
    std::vector<std::filesystem::path> overlay_roots_; // 从低到高保存，解析图片时逆序优先高优层
    std::size_t base_overlay_count_ = 0;               // 非热更基础 overlay 层数（如 resource_1080p），确保 attach_hotfix_layers 幂等不反转优先级
    std::filesystem::path overrides_root_;
    std::filesystem::path fallback_root_;
};

} // namespace petit
