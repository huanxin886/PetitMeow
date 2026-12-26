#include "test_framework.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/probe_runner.hpp"

namespace fs = std::filesystem;

namespace {

struct M5TempDir {
    fs::path path;
    explicit M5TempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_m5_test_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~M5TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_bytes(const fs::path& p, const std::vector<std::uint8_t>& data) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!data.empty()) {
        ofs.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
    }
}

void assert_json_strings_anonymous(const petit::JsonValue& val, const std::string& forbidden_tag) {
    if (val.is_string()) {
        const std::string& s = val.as_string();
        EXPECT_TRUE(s.find('/') == std::string::npos);
        EXPECT_TRUE(s.find('\\') == std::string::npos);
        EXPECT_TRUE(s.find(':') == std::string::npos);
        EXPECT_TRUE(s.find("..") == std::string::npos);
        if (!forbidden_tag.empty()) {
            EXPECT_TRUE(s.find(forbidden_tag) == std::string::npos);
        }
        return;
    }
    if (val.is_array()) {
        for (const auto& elem : val.as_array()) {
            assert_json_strings_anonymous(elem, forbidden_tag);
        }
        return;
    }
    if (val.is_object()) {
        for (const auto& kv : val.as_object()) {
            EXPECT_TRUE(kv.first.find('/') == std::string::npos);
            EXPECT_TRUE(kv.first.find('\\') == std::string::npos);
            EXPECT_TRUE(kv.first.find(':') == std::string::npos);
            assert_json_strings_anonymous(kv.second, forbidden_tag);
        }
    }
}

petit::Image make_synthetic_voxel_pano() {
    petit::Image pano(256, 256, 3);
    // 均匀草地底色（BGR）。
    pano.fill_bgr(70, 148, 82);
    // 绘制 1 棵高对比度暗绿树冠 + 底部暗树干，确保经典检测器稳定产出非空对象。
    pano.fill_rect_bgr({96, 88, 36, 32}, 32, 82, 26);
    pano.fill_rect_bgr({109, 120, 10, 14}, 24, 38, 56);
    // 添加 3 个亮橙红果点。
    pano.fill_rect_bgr({104, 96, 4, 4}, 20, 95, 235);
    pano.fill_rect_bgr({120, 98, 4, 4}, 20, 95, 235);
    pano.fill_rect_bgr({112, 108, 4, 4}, 20, 95, 235);
    return pano;
}

} // namespace

PETIT_TEST(M5HudMaskAndInferenceEpMapping) {
    // 1. InferenceEp 字符串解析与 MaaFramework 枚举值映射。
    EXPECT_EQ(petit::parse_inference_ep("auto"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("  AUTO\t"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("cpu"), petit::InferenceEp::Cpu);
    EXPECT_EQ(petit::parse_inference_ep("Cpu"), petit::InferenceEp::Cpu);
    EXPECT_EQ(petit::parse_inference_ep("ncnn"), petit::InferenceEp::Ncnn);
    EXPECT_EQ(petit::parse_inference_ep(" NCNN "), petit::InferenceEp::Ncnn);
    EXPECT_EQ(petit::parse_inference_ep("nnapi"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("xnnpack"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("cuda"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep(""), petit::InferenceEp::Auto);

    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Auto), 0);
    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Ncnn), 0);
    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Cpu), 1);
    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Auto)), "auto");
    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Ncnn)), "ncnn");
    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Cpu)), "cpu");

    // 2. HUD 掩膜清零左下摇杆与右下动作按钮，同时保留上方水域像素。
    petit::CoordMapper m720(1280, 720);
    petit::Image frame(1280, 720, 3);
    frame.fill_bgr(205, 130, 35);
    petit::mask_hud_for_fish_detect(frame, m720);

    // 上方水域与中间水面保持原色。
    EXPECT_EQ(frame.ptr(640, 180)[0], std::uint8_t{205});
    EXPECT_EQ(frame.ptr(640, 180)[1], std::uint8_t{130});
    EXPECT_EQ(frame.ptr(640, 180)[2], std::uint8_t{35});
    EXPECT_EQ(frame.ptr(391, 405)[0], std::uint8_t{205});
    EXPECT_EQ(frame.ptr(390, 404)[0], std::uint8_t{205});
    EXPECT_EQ(frame.ptr(959, 520)[0], std::uint8_t{205});
    EXPECT_EQ(frame.ptr(960, 519)[0], std::uint8_t{205});

    // 左下摇杆与右下按钮区域全通道清零。
    for (int ch = 0; ch < 3; ++ch) {
        EXPECT_EQ(frame.ptr(0, 719)[ch], std::uint8_t{0});
        EXPECT_EQ(frame.ptr(200, 560)[ch], std::uint8_t{0});
        EXPECT_EQ(frame.ptr(390, 405)[ch], std::uint8_t{0});
        EXPECT_EQ(frame.ptr(960, 520)[ch], std::uint8_t{0});
        EXPECT_EQ(frame.ptr(1279, 719)[ch], std::uint8_t{0});
    }
}

PETIT_TEST(M5FallbackVoxelDetectorPrimaryAndFallbacks) {
    M5TempDir tmp("voxel_fb");
    const fs::path valid_model = tmp.path / "voxel_n.onnx";
    write_bytes(valid_model, {0x08u, 0x08u, 0x12u, 0x05u, 'v', 'o', 'x', 'e', 'l'});
    const fs::path empty_model = tmp.path / "empty.onnx";
    write_bytes(empty_model, {});
    const fs::path missing_model = tmp.path / "does_not_exist.onnx";

    const petit::Image pano = make_synthetic_voxel_pano();
    petit::nav::IslandMeta meta{};
    meta.tile_size_px = 32.0;
    meta.pano_w = pano.width();
    meta.pano_h = pano.height();
    meta.grid_w = 8;
    meta.grid_h = 8;

    petit::nav::ClassicalVoxelObjectDetector classical;
    const auto classical_ref = classical.detect(pano.view(), meta);
    EXPECT_TRUE(classical_ref.ok());

    // A. 有效 ONNX 主检测器命中（返回对象 + 语义格）。
    auto det_ok = petit::nav::make_voxel_object_detector(
        valid_model,
        [](const petit::ImageView&, const petit::nav::IslandMeta&) {
            petit::nav::OnnxVoxelRawOutput raw{};
            raw.mask_w = 8;
            raw.mask_h = 8;
            raw.semantic_mask.assign(64, static_cast<std::uint8_t>(petit::nav::VoxelSemanticClass::Walkable));
            raw.semantic_mask[9] = static_cast<std::uint8_t>(petit::nav::VoxelSemanticClass::Cliff1);
            raw.boxes.push_back({petit::nav::VoxelSemanticClass::TreeFruit, 96.0, 96.0, 32.0, 32.0, 0.97});
            return petit::Result<petit::nav::OnnxVoxelRawOutput>::success(std::move(raw));
        });
    EXPECT_TRUE(det_ok.has_primary_onnx());
    const auto r_ok = det_ok.detect(pano.view(), meta);
    EXPECT_TRUE(r_ok.ok());
    EXPECT_TRUE(det_ok.used_onnx());
    EXPECT_EQ(det_ok.onnx_hit_count(), std::uint64_t{1});
    EXPECT_EQ(det_ok.fallback_count(), std::uint64_t{0});
    EXPECT_EQ(r_ok.value.objects.size(), std::size_t{1});
    EXPECT_EQ(r_ok.value.objects[0].detector, std::string("onnx_voxel_v2"));
    EXPECT_EQ(r_ok.value.grid.get(1, 1), petit::nav::GridCellKind::Cliff1);

    // B. 仅含非可行走语义掩膜（无框）的 ONNX 结果同样视为有效命中。
    auto det_mask_only = petit::nav::make_voxel_object_detector(
        valid_model,
        [](const petit::ImageView&, const petit::nav::IslandMeta&) {
            petit::nav::OnnxVoxelRawOutput raw{};
            raw.mask_w = 4;
            raw.mask_h = 4;
            raw.semantic_mask.assign(16, static_cast<std::uint8_t>(petit::nav::VoxelSemanticClass::Walkable));
            raw.semantic_mask[0] = static_cast<std::uint8_t>(petit::nav::VoxelSemanticClass::Water);
            return petit::Result<petit::nav::OnnxVoxelRawOutput>::success(std::move(raw));
        });
    const auto r_mask = det_mask_only.detect(pano.view(), meta);
    EXPECT_TRUE(r_mask.ok());
    EXPECT_TRUE(det_mask_only.used_onnx());
    EXPECT_EQ(det_mask_only.fallback_count(), std::uint64_t{0});

    // C. 回调抛出异常 -> 透明回退经典检测器。
    auto det_throw = petit::nav::make_voxel_object_detector(
        valid_model,
        [](const petit::ImageView&, const petit::nav::IslandMeta&)
            -> petit::Result<petit::nav::OnnxVoxelRawOutput> {
            throw std::runtime_error("simulated ORT crash");
        });
    EXPECT_TRUE(det_throw.has_primary_onnx());
    const auto r_throw = det_throw.detect(pano.view(), meta);
    EXPECT_TRUE(r_throw.ok());
    EXPECT_FALSE(det_throw.used_onnx());
    EXPECT_EQ(det_throw.fallback_count(), std::uint64_t{1});
    EXPECT_EQ(r_throw.value.objects.size(), classical_ref.value.objects.size());

    // D. 回调返回全空输出（无框且无非 Walkable 掩膜）-> 透明回退经典检测器。
    auto det_empty_out = petit::nav::make_voxel_object_detector(
        valid_model,
        [](const petit::ImageView&, const petit::nav::IslandMeta&) {
            return petit::Result<petit::nav::OnnxVoxelRawOutput>::success({});
        });
    const auto r_empty = det_empty_out.detect(pano.view(), meta);
    EXPECT_TRUE(r_empty.ok());
    EXPECT_FALSE(det_empty_out.used_onnx());
    EXPECT_EQ(det_empty_out.fallback_count(), std::uint64_t{1});
    EXPECT_EQ(r_empty.value.objects.size(), classical_ref.value.objects.size());

    // E. 回调返回尺寸损坏的 semantic_mask -> 透明回退经典检测器。
    auto det_bad_mask = petit::nav::make_voxel_object_detector(
        valid_model,
        [](const petit::ImageView&, const petit::nav::IslandMeta&) {
            petit::nav::OnnxVoxelRawOutput raw{};
            raw.mask_w = 4;
            raw.mask_h = 4;
            raw.semantic_mask = {1u, 2u}; // 期望 16 字节
            return petit::Result<petit::nav::OnnxVoxelRawOutput>::success(std::move(raw));
        });
    const auto r_bad = det_bad_mask.detect(pano.view(), meta);
    EXPECT_TRUE(r_bad.ok());
    EXPECT_FALSE(det_bad_mask.used_onnx());
    EXPECT_EQ(det_bad_mask.fallback_count(), std::uint64_t{1});

    // F. 模型缺失 / 0 字节文件 / 空回调 -> 不挂载 ONNX 主检测器，直走经典路径。
    auto dummy_cb = [](const petit::ImageView&, const petit::nav::IslandMeta&) {
        return petit::Result<petit::nav::OnnxVoxelRawOutput>::failure("should not be invoked");
    };
    auto det_missing = petit::nav::make_voxel_object_detector(missing_model, dummy_cb);
    EXPECT_FALSE(det_missing.has_primary_onnx());
    EXPECT_EQ(det_missing.name(), std::string("classical_voxel_v1"));
    EXPECT_TRUE(det_missing.detect(pano.view(), meta).ok());
    EXPECT_FALSE(det_missing.used_onnx());
    EXPECT_EQ(det_missing.fallback_count(), std::uint64_t{1});

    auto det_zero = petit::nav::make_voxel_object_detector(empty_model, dummy_cb);
    EXPECT_FALSE(det_zero.has_primary_onnx());

    auto det_null_cb = petit::nav::make_voxel_object_detector(valid_model, nullptr);
    EXPECT_FALSE(det_null_cb.has_primary_onnx());
    EXPECT_TRUE(det_null_cb.detect(pano.view(), meta).ok());
    EXPECT_EQ(det_null_cb.fallback_count(), std::uint64_t{1});
}

PETIT_TEST(M5OnnxModelDescriptorInspection) {
    M5TempDir tmp("onnx_desc");

    // 1. 合法合成 ModelProto 头部（ir_version=8 + producer_name）。
    const fs::path good = tmp.path / "nested" / "synth_multi.onnx";
    write_bytes(good, {0x08u, 0x08u, 0x12u, 0x05u, 'p', 'e', 't', 'i', 't'});
    const auto d_good = petit::inspect_onnx_model_descriptor(good);
    EXPECT_TRUE(d_good.exists);
    EXPECT_EQ(d_good.size_bytes, std::uint64_t{9});
    EXPECT_TRUE(d_good.has_magic_ok);
    EXPECT_EQ(d_good.filename, std::string("synth_multi.onnx"));
    EXPECT_TRUE(d_good.filename.find('/') == std::string::npos);
    EXPECT_TRUE(d_good.filename.find('\\') == std::string::npos);
    EXPECT_TRUE(d_good.filename.find(':') == std::string::npos);

    // 2. 其他合法 ModelProto 首个字段标签（单字节 0x3A/0x42 与双字节 0xA2 0x01 / 0xCA 0x01 / 0xD2 0x01）。
    const fs::path good_graph = tmp.path / "graph_first.onnx";
    write_bytes(good_graph, {0x3Au, 0x02u, 0x0Au, 0x00u});
    EXPECT_TRUE(petit::inspect_onnx_model_descriptor(good_graph).has_magic_ok);

    const fs::path good_training = tmp.path / "training_first.onnx";
    write_bytes(good_training, {0xA2u, 0x01u, 0x02u, 0x0Au, 0x00u});
    EXPECT_TRUE(petit::inspect_onnx_model_descriptor(good_training).has_magic_ok);

    const fs::path good_funcs = tmp.path / "functions_first.onnx";
    write_bytes(good_funcs, {0xCAu, 0x01u, 0x02u, 0x0Au, 0x00u});
    EXPECT_TRUE(petit::inspect_onnx_model_descriptor(good_funcs).has_magic_ok);

    const fs::path good_cfg = tmp.path / "config_first.onnx";
    write_bytes(good_cfg, {0xD2u, 0x01u, 0x00u});
    EXPECT_TRUE(petit::inspect_onnx_model_descriptor(good_cfg).has_magic_ok);

    // 3. 损坏/非 ONNX 内容（ASCII 文本 / BMP "BM..." / ir_version 越界 / 截断与超长 varint / 单字节）。
    const fs::path bad_text = tmp.path / "plain.onnx";
    write_bytes(bad_text, {'n', 'o', 't', '_', 'o', 'n', 'n', 'x'});
    const auto d_bad = petit::inspect_onnx_model_descriptor(bad_text);
    EXPECT_TRUE(d_bad.exists);
    EXPECT_EQ(d_bad.size_bytes, std::uint64_t{8});
    EXPECT_FALSE(d_bad.has_magic_ok);

    // 短 BMP："BM..." 0x42 + len 0x4D (77) > 剩余字节 -> 拒绝。
    const fs::path bad_bmp_short = tmp.path / "short_bmp.onnx";
    write_bytes(bad_bmp_short, {'B', 'M', 0x10u, 0x00u, 0x00u, 0x00u, 0u, 0u, 0u, 0u, 0x0Eu, 0u, 0u, 0u, 0u, 0u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_bmp_short).has_magic_ok);

    // 完整 >=79B 标准 BMP 文件头同样拒绝。
    std::vector<std::uint8_t> bmp_full(96u, 0u);
    bmp_full[0] = 'B';
    bmp_full[1] = 'M';
    bmp_full[2] = 96u;
    const fs::path bad_bmp_full = tmp.path / "full_bmp.onnx";
    write_bytes(bad_bmp_full, bmp_full);
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_bmp_full).has_magic_ok);

    // 截断 varint 与超过 10 字节未终止 varint 均拒绝。
    const fs::path bad_trunc_varint = tmp.path / "trunc_varint.onnx";
    write_bytes(bad_trunc_varint, {0x08u, 0x80u, 0x80u, 0x80u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_trunc_varint).has_magic_ok);

    const fs::path bad_trunc_2b = tmp.path / "trunc_2b_tag.onnx";
    write_bytes(bad_trunc_2b, {0xA2u, 0x01u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_trunc_2b).has_magic_ok);

    const fs::path bad_long_varint = tmp.path / "long_varint.onnx";
    write_bytes(bad_long_varint, {0x08u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x81u, 0x01u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_long_varint).has_magic_ok);

    // 声称长度超出文件剩余字节的 length-delimited 字段拒绝。
    const fs::path bad_len_overflow = tmp.path / "len_overflow.onnx";
    write_bytes(bad_len_overflow, {0x3Au, 0x40u, 0x0Au, 0x00u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_len_overflow).has_magic_ok);

    const fs::path bad_ir0 = tmp.path / "ir0.onnx";
    write_bytes(bad_ir0, {0x08u, 0x00u, 0x12u, 0x00u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_ir0).has_magic_ok);

    // ir_version = 1001 (0xE9 0x07) > 1000 -> 拒绝。
    const fs::path bad_ir_hi = tmp.path / "ir_high.onnx";
    write_bytes(bad_ir_hi, {0x08u, 0xE9u, 0x07u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(bad_ir_hi).has_magic_ok);

    const fs::path one_byte = tmp.path / "tiny.onnx";
    write_bytes(one_byte, {0x08u});
    EXPECT_FALSE(petit::inspect_onnx_model_descriptor(one_byte).has_magic_ok);

    // 4. 空文件。
    const fs::path empty = tmp.path / "empty.onnx";
    write_bytes(empty, {});
    const auto d_empty = petit::inspect_onnx_model_descriptor(empty);
    EXPECT_TRUE(d_empty.exists);
    EXPECT_EQ(d_empty.size_bytes, std::uint64_t{0});
    EXPECT_FALSE(d_empty.has_magic_ok);
    EXPECT_EQ(d_empty.filename, std::string("empty.onnx"));

    // 5. 缺失文件。
    const fs::path missing = tmp.path / "missing_model.onnx";
    const auto d_missing = petit::inspect_onnx_model_descriptor(missing);
    EXPECT_FALSE(d_missing.exists);
    EXPECT_EQ(d_missing.size_bytes, std::uint64_t{0});
    EXPECT_FALSE(d_missing.has_magic_ok);
    EXPECT_EQ(d_missing.filename, std::string("missing_model.onnx"));

#ifdef PETIT_REPO_RESOURCE_DIR
    // 6. 校验仓库真实 fish_det.onnx 与 fish_det_int8.onnx 通过轻量 magic 检查。
    const fs::path real_fish =
        fs::path(PETIT_REPO_RESOURCE_DIR) / "model" / "detect" / "fishing" / "fish_det.onnx";
    std::error_code ec;
    if (fs::is_regular_file(real_fish, ec) && !ec) {
        const auto d_real = petit::inspect_onnx_model_descriptor(real_fish);
        EXPECT_TRUE(d_real.exists);
        EXPECT_TRUE(d_real.size_bytes > 1000000u);
        EXPECT_TRUE(d_real.has_magic_ok);
        EXPECT_EQ(d_real.filename, std::string("fish_det.onnx"));
    }
    const fs::path real_fish_int8 =
        fs::path(PETIT_REPO_RESOURCE_DIR) / "model" / "detect" / "fishing" / "fish_det_int8.onnx";
    if (fs::is_regular_file(real_fish_int8, ec) && !ec) {
        const auto d_int8 = petit::inspect_onnx_model_descriptor(real_fish_int8);
        EXPECT_TRUE(d_int8.exists);
        EXPECT_TRUE(d_int8.size_bytes > 1000000u);
        EXPECT_TRUE(d_int8.has_magic_ok);
        EXPECT_EQ(d_int8.filename, std::string("fish_det_int8.onnx"));
    }
#endif
}

PETIT_TEST(M5ProbeWaterVisionReportsAnonymousNnModels) {
    M5TempDir tmp("probe_nn_meta");
    const fs::path pi_root = tmp.path / "secret_user_home_12345";
    const fs::path res_root = pi_root / "resource";
    const fs::path ov_root = pi_root / "overrides";
    fs::create_directories(ov_root);

    write_bytes(res_root / "model" / "detect" / "fishing" / "fish_det.onnx",
                {0x08u, 0x08u, 0x12u, 0x04u, 'f', 'i', 's', 'h'});
    write_bytes(res_root / "model" / "detect" / "fishing" / "fish_det_int8.onnx",
                {0x08u, 0x09u, 0x12u, 0x05u, 'f', 'i', 's', 'h', '8', 0x3Au, 0x00u});
    write_bytes(res_root / "model" / "coastal" / "coastal_seg.onnx",
                {0x08u, 0x08u, 0x12u, 0x03u, 's', 'e', 'g'});

    petit::Image img(320, 180, 3);
    img.fill_bgr(110, 175, 205);
    img.fill_rect_bgr({0, 20, 160, 150}, 210, 120, 20);
    const fs::path png_path = tmp.path / "water_sample.png";
    const auto saved = petit::nav::save_png_file(png_path, img.view());
    EXPECT_TRUE(saved.ok());

    petit::ProbeOptions opts{};
    opts.default_pi_root = pi_root;
    opts.default_overrides_dir = ov_root;

    petit::JsonValue req = petit::JsonValue::object();
    req.set("op", "inspect_water_vision");
    req.set("image_path", png_path.string());
    req.set("mode", "ocean");
    req.set("use_onnx", false);

    const auto resp = petit::run_probe_request(req, opts);
    EXPECT_EQ(resp.exit_code, petit::kProbeExitOk);
    const auto* nn = resp.body.find("nn_models");
    EXPECT_TRUE(nn != nullptr && nn->is_object());

    const auto* m_fish = nn->find("fish_det.onnx");
    EXPECT_TRUE(m_fish != nullptr && m_fish->is_object());
    EXPECT_TRUE(m_fish->find("exists")->as_bool());
    EXPECT_EQ(m_fish->find("size_bytes")->as_int64(), std::int64_t{8});
    EXPECT_TRUE(m_fish->find("has_magic_ok")->as_bool());
    EXPECT_EQ(m_fish->find("filename")->as_string(), std::string("fish_det.onnx"));

    const auto* m_fish_int8 = nn->find("fish_det_int8.onnx");
    EXPECT_TRUE(m_fish_int8 != nullptr && m_fish_int8->is_object());
    EXPECT_TRUE(m_fish_int8->find("exists")->as_bool());
    EXPECT_EQ(m_fish_int8->find("size_bytes")->as_int64(), std::int64_t{11});
    EXPECT_TRUE(m_fish_int8->find("has_magic_ok")->as_bool());
    EXPECT_EQ(m_fish_int8->find("filename")->as_string(), std::string("fish_det_int8.onnx"));

    const auto* m_seg = nn->find("coastal_seg.onnx");
    EXPECT_TRUE(m_seg != nullptr && m_seg->is_object());
    EXPECT_TRUE(m_seg->find("exists")->as_bool());
    EXPECT_EQ(m_seg->find("size_bytes")->as_int64(), std::int64_t{7});
    EXPECT_TRUE(m_seg->find("has_magic_ok")->as_bool());
    EXPECT_EQ(m_seg->find("filename")->as_string(), std::string("coastal_seg.onnx"));

    const auto* m_reticle = nn->find("reticle_cls.onnx");
    EXPECT_TRUE(m_reticle != nullptr && m_reticle->is_object());
    EXPECT_FALSE(m_reticle->find("exists")->as_bool());
    EXPECT_EQ(m_reticle->find("filename")->as_string(), std::string("reticle_cls.onnx"));

    for (const char* expected_name : {
             "coastal_seg_int8.onnx",
             "reticle_cls_int8.onnx",
             "inland_seg_v7.onnx",
             "inland_seg_v7_int8.onnx",
             "beach_seg.onnx",
             "beach_seg_int8.onnx",
             "beachcombing_det.onnx",
             "beachcombing_det_int8.onnx",
             "beachcombing_det_crop.onnx",
             "beachcombing_det_crop_int8.onnx",
         }) {
        const auto* entry = nn->find(expected_name);
        EXPECT_TRUE(entry != nullptr && entry->is_object());
        EXPECT_EQ(entry->find("filename")->as_string(), std::string(expected_name));
    }

    const auto* m_voxel = nn->find("voxel_n.onnx");
    EXPECT_TRUE(m_voxel != nullptr && m_voxel->is_object());
    EXPECT_FALSE(m_voxel->find("exists")->as_bool());
    EXPECT_EQ(m_voxel->find("size_bytes")->as_int64(), std::int64_t{0});
    EXPECT_FALSE(m_voxel->find("has_magic_ok")->as_bool());
    EXPECT_EQ(m_voxel->find("filename")->as_string(), std::string("voxel_n.onnx"));

    // 严格匿名校验：nn_models 绝不能包含任何路径分隔符、盘符冒号或目录名/PII。
    assert_json_strings_anonymous(*nn, "secret_user_home_12345");
    const std::string dumped = nn->dump();
    EXPECT_TRUE(dumped.find('/') == std::string::npos);
    EXPECT_TRUE(dumped.find('\\') == std::string::npos);
    EXPECT_TRUE(dumped.find("secret_user_home_12345") == std::string::npos);
}
