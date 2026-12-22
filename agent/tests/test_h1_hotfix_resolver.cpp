#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "petit/resource_resolver.hpp"
#include "test_framework.hpp"

namespace {
namespace fs = std::filesystem;

void write_text_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << content;
}

std::string read_text_file(const fs::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

struct ScopedTempDir {
    fs::path dir;
    explicit ScopedTempDir(const std::string& tag) {
        dir = fs::temp_directory_path() / ("petit_h1_" + tag);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

} // namespace

PETIT_TEST(H1HotfixOverlayPriorityAndDataLayerPaths) {
    using namespace petit;
    ScopedTempDir tmp("overlay_prio");
    const fs::path pi_root = tmp.dir / "pi";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/data/task_profiles/routine.json", R"({"layer":"bundled"})");
    write_text_file(pi_root / "resource/image/ui/mail.png", "bundled_720");
    write_text_file(pi_root / "resource_1080p/presets/default_anchors.json", R"({"ref_height":1080})");
    write_text_file(pi_root / "resource_1080p/image/ui/mail.png", "bundled_1080");
    write_text_file(pi_root / "resource_1080p/image/ui/bag.png", "bundled_1080_bag");

    // 安装独立热更层：覆写 720p data 与 1080p mail.png，同时不触碰 bundled 模型与 bag.png。
    write_text_file(pi_root / "hotfix/resource/data/task_profiles/routine.json", R"({"layer":"hotfix"})");
    write_text_file(pi_root / "hotfix/resource/image/ui/mail.png", "hotfix_720");
    write_text_file(pi_root / "hotfix/resource_1080p/image/ui/mail.png", "hotfix_1080");

    // 用户 overrides 始终拥有最高优先级。
    write_text_file(pi_root / "overrides/data/task_profiles/routine.json", R"({"layer":"overrides"})");

    const std::string pi_res_1080 = R"({"name":"hd_1080p","path":["./resource","./resource_1080p"]})";
    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, pi_res_1080);

    // 1. data_layer_paths 按低->高严格输出 bundled -> hotfix -> overrides
    const auto layers = rr.data_layer_paths("task_profiles/routine.json");
    EXPECT_EQ(layers.size(), std::size_t{3});
    EXPECT_EQ(read_text_file(layers[0]), std::string(R"({"layer":"bundled"})"));
    EXPECT_EQ(read_text_file(layers[1]), std::string(R"({"layer":"hotfix"})"));
    EXPECT_EQ(read_text_file(layers[2]), std::string(R"({"layer":"overrides"})"));

    // 2. resolve_data 命中最高层 overrides
    const auto resolved_data = rr.resolve_data("task_profiles/routine.json");
    EXPECT_TRUE(resolved_data.has_value());
    EXPECT_EQ(read_text_file(*resolved_data), std::string(R"({"layer":"overrides"})"));

    // 3. 1080p 模式下热更 1080p 模板覆盖内置 1080p，且缩放系数保持 720/1080
    const auto mail_img = rr.resolve_image("ui/mail.png");
    EXPECT_TRUE(mail_img.has_value());
    EXPECT_EQ(read_text_file(*mail_img), std::string("hotfix_1080"));
    EXPECT_TRUE(rr.resolve_image_scale_factor("ui/mail.png") < 0.7);

    // 4. 未被热更覆盖的 1080p 模板仍回落至内置 resource_1080p
    const auto bag_img = rr.resolve_image("ui/bag.png");
    EXPECT_TRUE(bag_img.has_value());
    EXPECT_EQ(read_text_file(*bag_img), std::string("bundled_1080_bag"));

    // 5. 路径穿越必须被拦截
    EXPECT_TRUE(rr.data_layer_paths("../interface.json").empty());
}

PETIT_TEST(H1Hotfix720pOnlyIgnores1080pHotfixLayer) {
    using namespace petit;
    ScopedTempDir tmp("720_only");
    const fs::path pi_root = tmp.dir / "pi";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/image/ui/mail.png", "bundled_720");
    write_text_file(pi_root / "hotfix/resource/image/ui/mail.png", "hotfix_720");
    write_text_file(pi_root / "hotfix/resource_1080p/image/ui/mail.png", "hotfix_1080");

    const std::string pi_res_720 = R"({"name":"sd_720p","path":["./resource"]})";
    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, pi_res_720);

    const auto mail_img = rr.resolve_image("ui/mail.png");
    EXPECT_TRUE(mail_img.has_value());
    EXPECT_EQ(read_text_file(*mail_img), std::string("hotfix_720"));
    EXPECT_TRUE(rr.resolve_image_scale_factor("ui/mail.png") > 0.99);
}

PETIT_TEST(H1ModelHotfixIndependentOverlayPriority) {
    using namespace petit;
    ScopedTempDir tmp("model_hotfix");
    const fs::path pi_root = tmp.dir / "pi";

    write_text_file(pi_root / "interface.json", R"({"interface_version":2})");
    write_text_file(pi_root / "resource/model/coastal/coastal_seg_int8.onnx", "bundled_coastal");
    write_text_file(pi_root / "resource/model/coastal/beach_seg_int8.onnx", "bundled_beach");
    write_text_file(pi_root / "resource/model/tree/chop_tile_seg_int8.onnx", "bundled_chop");

    // 单独热更 coastal_seg_int8.onnx 至 pi/model-hotfix/model/...，不触碰其他内置模型与配置热更。
    write_text_file(pi_root / "hotfix/resource/data/task_profiles/routine.json", R"({"ok":true})");
    write_text_file(pi_root / "model-hotfix/model/coastal/coastal_seg_int8.onnx", "hotfix_coastal_v2");
    write_text_file(pi_root / "overrides/model/tree/chop_tile_seg_int8.onnx", "user_override_chop");

    const ResourceResolver rr = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");

    const auto c = rr.resolve_model("coastal/coastal_seg_int8.onnx");
    EXPECT_TRUE(c.has_value());
    EXPECT_EQ(read_text_file(*c), std::string("hotfix_coastal_v2"));

    // 未被热更的同目录模型无缝回落内置包。
    const auto b = rr.resolve_model("coastal/beach_seg_int8.onnx");
    EXPECT_TRUE(b.has_value());
    EXPECT_EQ(read_text_file(*b), std::string("bundled_beach"));

    // 用户手工 overrides/model 仍保持最高优先级。
    const auto t = rr.resolve_model("tree/chop_tile_seg_int8.onnx");
    EXPECT_TRUE(t.has_value());
    EXPECT_EQ(read_text_file(*t), std::string("user_override_chop"));

    // model_search_dirs 优先序：model-hotfix/model/coastal 在 resource/model/coastal 之前。
    const auto dirs = rr.model_search_dirs("coastal");
    EXPECT_TRUE(dirs.size() >= std::size_t{2});
    EXPECT_EQ(dirs[0], (pi_root / "model-hotfix/model/coastal").lexically_normal());
    EXPECT_EQ(dirs[1], (pi_root / "resource/model/coastal").lexically_normal());

    // 二次显式传入自定义热更目录时必须幂等替换旧默认热更层，且保持 model-hotfix 严格高于自定义 hotfix_dir。
    const fs::path custom_hf = tmp.dir / "custom_hf";
    write_text_file(custom_hf / "data/task_profiles/routine.json", R"({"layer":"custom_hf"})");
    write_text_file(custom_hf / "model/coastal/coastal_seg_int8.onnx", "custom_hf_should_not_beat_model_hotfix");
    ResourceResolver rr2 = ResourceResolver::from_pi_resource_json(pi_root, R"({"path":["./resource"]})");
    rr2.attach_hotfix_layers(pi_root, custom_hf.string(), {}, {});
    const auto d2 = rr2.resolve_data("task_profiles/routine.json");
    EXPECT_TRUE(d2.has_value());
    EXPECT_EQ(read_text_file(*d2), std::string(R"({"layer":"custom_hf"})"));
    const auto c2 = rr2.resolve_model("coastal/coastal_seg_int8.onnx");
    EXPECT_TRUE(c2.has_value());
    EXPECT_EQ(read_text_file(*c2), std::string("hotfix_coastal_v2"));
    // 默认 pi/hotfix/resource 不应残留于 overlay_resource_roots
    for (const auto& ov : rr2.overlay_resource_roots()) {
        EXPECT_TRUE(ov != (pi_root / "hotfix/resource").lexically_normal());
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_h1_hotfix_resolver] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
