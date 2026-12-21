#include "test_framework.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"

namespace fs = std::filesystem;

namespace {

fs::path resolve_repo_resource_dir_ai_cfg() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

struct ScopedTempDir {
    fs::path path;

    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_ai_cfg_test_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class ScopedEnvVar {
public:
    ScopedEnvVar(const char* name, std::optional<std::string> new_val) : name_(name) {
        if (const char* old = std::getenv(name); old != nullptr) {
            old_val_ = std::string(old);
        }
        apply(new_val);
    }

    ~ScopedEnvVar() {
        apply(old_val_);
    }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        if (val.has_value()) {
            _putenv_s(name_.c_str(), val->c_str());
        } else {
            _putenv_s(name_.c_str(), "");
        }
#else
        if (val.has_value()) {
            setenv(name_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

    std::string name_;
    std::optional<std::string> old_val_;
};

void write_text_file(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

// 写入具备合法 ONNX ModelProto protobuf 顶层魔数的占位文件（ir_version=7 + producer_name="test"）。
void write_valid_onnx_stub(const fs::path& p) {
    static constexpr std::uint8_t kStub[] = {
        0x08u, 0x07u,                                     // field 1 (ir_version) = 7
        0x12u, 0x04u, 't', 'e', 's', 't',                 // field 2 (producer_name) = "test"
        0x28u, 0x01u,                                     // field 5 (model_version) = 1
    };
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(kStub), static_cast<std::streamsize>(sizeof(kStub)));
}

} // namespace

PETIT_TEST(CpuPossibleRangeParser) {
    EXPECT_EQ(petit::parse_cpu_range_list("0-7").value_or(-1), 8);
    EXPECT_EQ(petit::parse_cpu_range_list("0-3,4-7").value_or(-1), 8);
    EXPECT_EQ(petit::parse_cpu_range_list("0-11\n").value_or(-1), 12);
    EXPECT_EQ(petit::parse_cpu_range_list("0").value_or(-1), 1);
    EXPECT_EQ(petit::parse_cpu_range_list(" 0-3, 6-7 \r\n").value_or(-1), 6);
    // 重叠范围去重校验，防止异常重复段虚高核数。
    EXPECT_EQ(petit::parse_cpu_range_list("0-3,2-5").value_or(-1), 6);

    EXPECT_FALSE(petit::parse_cpu_range_list("").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("   \n").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("abc").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("7-3").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("-1").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("0,,1").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("0-300").has_value());
    EXPECT_FALSE(petit::parse_cpu_range_list("0-1-2").has_value());

    // 逐级回退链：possible -> present -> cpu[0-9]+ -> fallback_hw_concurrency -> 1
    ScopedTempDir tmp("cpu_probe");
    const fs::path sys_dir = tmp.path / "sys_cpu";
    write_text_file(sys_dir / "possible", "0-7\n");
    write_text_file(sys_dir / "present", "0-3\n");
    EXPECT_EQ(petit::probe_real_cpu_cores_from_dir(sys_dir, 4u), 8);

    // possible 乱码时优雅回退 present
    write_text_file(sys_dir / "possible", "not-a-range\n");
    EXPECT_EQ(petit::probe_real_cpu_cores_from_dir(sys_dir, 2u), 4);

    // possible 与 present 均损坏时回退 cpu[0-9]+ 目录计数
    write_text_file(sys_dir / "present", "");
    std::error_code ec;
    for (int i = 0; i < 6; ++i) {
        fs::create_directories(sys_dir / ("cpu" + std::to_string(i)), ec);
    }
    fs::create_directories(sys_dir / "cpufreq", ec);
    fs::create_directories(sys_dir / "cpuidle", ec);
    EXPECT_EQ(petit::probe_real_cpu_cores_from_dir(sys_dir, 2u), 6);

    // 全部 sysfs 信息不可用时回退 fallback_hw_concurrency（含最小保底 1）
    const fs::path empty_dir = tmp.path / "empty_cpu";
    fs::create_directories(empty_dir, ec);
    EXPECT_EQ(petit::probe_real_cpu_cores_from_dir(empty_dir, 12u), 12);
    EXPECT_TRUE(petit::probe_real_cpu_cores_from_dir(tmp.path / "missing", 0u) >= 1);
}

PETIT_TEST(OrtHardCapFormulaAndClamp) {
    // -4/0/1/2/3/4/6/8/10/12/16/20 核严格对齐 <=50% 硬上限表
    EXPECT_EQ(petit::compute_ort_hard_cap(-4), 1);
    EXPECT_EQ(petit::compute_ort_hard_cap(0), 1);
    EXPECT_EQ(petit::compute_ort_hard_cap(1), 1);
    EXPECT_EQ(petit::compute_ort_hard_cap(2), 1);
    EXPECT_EQ(petit::compute_ort_hard_cap(3), 1);
    EXPECT_EQ(petit::compute_ort_hard_cap(4), 2);
    EXPECT_EQ(petit::compute_ort_hard_cap(6), 3);
    EXPECT_EQ(petit::compute_ort_hard_cap(8), 4);
    EXPECT_EQ(petit::compute_ort_hard_cap(10), 5);
    EXPECT_EQ(petit::compute_ort_hard_cap(12), 6);
    EXPECT_EQ(petit::compute_ort_hard_cap(16), 8);
    EXPECT_EQ(petit::compute_ort_hard_cap(20), 10);

    // 预算分配不变量：B=1 -> 禁并行；B=2 -> (1,1)；B=3 -> (1,2)；B=4 -> (2,2)
    {
        const auto cfg = petit::InferenceConfig::from_cores(2, 0);
        EXPECT_EQ(cfg.hard_cap_threads, 1);
        EXPECT_EQ(cfg.effective_budget(), 1);
        EXPECT_FALSE(cfg.allow_parallel_dual_model());
        EXPECT_EQ(cfg.parallel_seg_threads(), 1);
        EXPECT_EQ(cfg.parallel_fish_threads(), 1);
        EXPECT_EQ(cfg.single_model_threads(), 1);
    }
    {
        const auto cfg = petit::InferenceConfig::from_cores(4, 0);
        EXPECT_EQ(cfg.hard_cap_threads, 2);
        EXPECT_EQ(cfg.effective_budget(), 2);
        EXPECT_TRUE(cfg.allow_parallel_dual_model());
        EXPECT_EQ(cfg.parallel_seg_threads(), 1);
        EXPECT_EQ(cfg.parallel_fish_threads(), 1);
        EXPECT_EQ(cfg.single_model_threads(), 2);
        EXPECT_EQ(cfg.parallel_seg_threads() + cfg.parallel_fish_threads(), cfg.effective_budget());
    }
    {
        const auto cfg = petit::InferenceConfig::from_cores(6, 0);
        EXPECT_EQ(cfg.hard_cap_threads, 3);
        EXPECT_EQ(cfg.effective_budget(), 3);
        EXPECT_TRUE(cfg.allow_parallel_dual_model());
        EXPECT_EQ(cfg.parallel_seg_threads(), 1);
        EXPECT_EQ(cfg.parallel_fish_threads(), 2);
        EXPECT_EQ(cfg.single_model_threads(), 3);
        EXPECT_EQ(cfg.parallel_seg_threads() + cfg.parallel_fish_threads(), cfg.effective_budget());
    }
    {
        const auto cfg = petit::InferenceConfig::from_cores(8, 0);
        EXPECT_EQ(cfg.hard_cap_threads, 4);
        EXPECT_EQ(cfg.effective_budget(), 4);
        EXPECT_TRUE(cfg.allow_parallel_dual_model());
        EXPECT_EQ(cfg.parallel_seg_threads(), 2);
        EXPECT_EQ(cfg.parallel_fish_threads(), 2);
        EXPECT_EQ(cfg.single_model_threads(), 4);
        EXPECT_EQ(cfg.parallel_seg_threads() + cfg.parallel_fish_threads(), cfg.effective_budget());
    }

    // 环境变量 PETIT_ORT_THREADS 防篡改钳位校验
    {
        ScopedEnvVar guard("PETIT_ORT_THREADS", "99");
        const auto cfg2 = petit::InferenceConfig::from_env(/*real_cores_override=*/2);
        EXPECT_EQ(cfg2.hard_cap_threads, 1);
        EXPECT_EQ(cfg2.effective_budget(), 1);
        EXPECT_FALSE(cfg2.allow_parallel_dual_model());

        const auto cfg8 = petit::InferenceConfig::from_env(/*real_cores_override=*/8);
        EXPECT_EQ(cfg8.hard_cap_threads, 4);
        EXPECT_EQ(cfg8.effective_budget(), 4);
        EXPECT_TRUE(cfg8.allow_parallel_dual_model());

        const auto cfg16 = petit::InferenceConfig::from_env(/*real_cores_override=*/16);
        EXPECT_EQ(cfg16.hard_cap_threads, 8);
        EXPECT_EQ(cfg16.effective_budget(), 8);
        EXPECT_TRUE(cfg16.allow_parallel_dual_model());
    }
    {
        ScopedEnvVar guard("PETIT_ORT_THREADS", "1");
        const auto cfg16 = petit::InferenceConfig::from_env(/*real_cores_override=*/16);
        EXPECT_EQ(cfg16.hard_cap_threads, 8);
        EXPECT_EQ(cfg16.effective_budget(), 1);
        EXPECT_FALSE(cfg16.allow_parallel_dual_model());
    }
    {
        ScopedEnvVar guard("PETIT_ORT_THREADS", "invalid_value");
        const auto cfg16 = petit::InferenceConfig::from_env(/*real_cores_override=*/16);
        EXPECT_EQ(cfg16.configured_threads, 0);
        EXPECT_EQ(cfg16.effective_budget(), 8);
    }
}

PETIT_TEST(ModelVariantResolutionAndFallback) {
    ScopedTempDir tmp("variant_resolve");
    const fs::path res_root = tmp.path / "resource";
    const fs::path ov_root = tmp.path / "overrides";
    const fs::path res_fish_dir = res_root / "model/detect/fishing";
    const fs::path ov_fish_dir = ov_root / "model/detect/fishing";

    write_valid_onnx_stub(res_fish_dir / "fish_det.onnx");
    write_valid_onnx_stub(res_fish_dir / "fish_det_int8_qdq_fast.onnx");
    write_valid_onnx_stub(res_fish_dir / "fish_det_int8_qdq_hiacc.onnx");
    write_valid_onnx_stub(res_fish_dir / "fish_det_int8_qdq_balanced.onnx");

    petit::ResourceResolver resolver(res_root, ov_root);

    // 1) int8 精准按 balanced > hiacc > fast 优先级命中
    {
        const auto v = petit::resolve_model_variant(resolver, "detect/fishing", "fish_det", "int8");
        EXPECT_EQ(v.filename, std::string("fish_det_int8_qdq_balanced.onnx"));
        EXPECT_EQ(v.resolved, petit::ModelPrecision::Int8);
        EXPECT_FALSE(v.fell_back);
        EXPECT_EQ(v.path, (res_fish_dir / "fish_det_int8_qdq_balanced.onnx").lexically_normal());
    }

    // 2) overrides 层同精度压过 resource 层
    write_valid_onnx_stub(ov_fish_dir / "fish_det_int8_qdq_balanced.onnx");
    {
        const auto v = petit::resolve_model_variant(resolver, "detect/fishing", "fish_det", "int8");
        EXPECT_EQ(v.filename, std::string("fish_det_int8_qdq_balanced.onnx"));
        EXPECT_EQ(v.path, (ov_fish_dir / "fish_det_int8_qdq_balanced.onnx").lexically_normal());
        EXPECT_FALSE(v.fell_back);
    }

    // 3) <stem>_int8.onnx 优先级高于 qdq_balanced
    write_valid_onnx_stub(res_fish_dir / "fish_det_int8.onnx");
    {
        const auto v = petit::resolve_model_variant(resolver, "detect/fishing", "fish_det", "int8");
        EXPECT_EQ(v.filename, std::string("fish_det_int8.onnx"));
        EXPECT_FALSE(v.fell_back);
    }

    // 4) 请求不存在的 fp16 时优雅回退默认 fish_det.onnx
    {
        const auto v = petit::resolve_model_variant(resolver, "detect/fishing", "fish_det", "fp16");
        EXPECT_EQ(v.filename, std::string("fish_det.onnx"));
        EXPECT_EQ(v.resolved, petit::ModelPrecision::Fp32);
        EXPECT_TRUE(v.fell_back);
        EXPECT_EQ(v.fallback_reason, std::string("variant_missing"));
    }

    // 5) 损坏的 0 字节文件与非 ONNX 文本垃圾文件均被拒收并优雅回退基准 .onnx
    write_text_file(ov_fish_dir / "fish_det_fp16.onnx", "");
    write_text_file(ov_fish_dir / "fish_det_fp16_weights.onnx", "not_a_valid_onnx_model_file");
    {
        const auto v = petit::resolve_model_variant(resolver, "detect/fishing", "fish_det", "fp16");
        EXPECT_EQ(v.filename, std::string("fish_det.onnx"));
        EXPECT_EQ(v.resolved, petit::ModelPrecision::Fp32);
        EXPECT_TRUE(v.fell_back);
        EXPECT_TRUE(v.fallback_reason.rfind("variant_corrupt:", 0) == 0);
    }

    // 6) 若所有固定 int8 名均不存在，通配 <stem>_int8*.onnx 按 ASCII 字典序命中第一个合法文件
    {
        ScopedTempDir glob_tmp("variant_glob");
        const fs::path g_res = glob_tmp.path / "resource";
        const fs::path g_dir = g_res / "model/coastal";
        write_valid_onnx_stub(g_dir / "coastal_seg.onnx");
        write_valid_onnx_stub(g_dir / "coastal_seg_int8_zeta.onnx");
        write_valid_onnx_stub(g_dir / "coastal_seg_int8_alpha.onnx");
        petit::ResourceResolver g_resolver(g_res, fs::path{});
        const auto v = petit::resolve_model_variant(g_resolver, "coastal", "coastal_seg", "int8");
        EXPECT_EQ(v.filename, std::string("coastal_seg_int8_alpha.onnx"));
        EXPECT_EQ(v.resolved, petit::ModelPrecision::Int8);
        EXPECT_FALSE(v.fell_back);
    }

    // 7) ORT 运行期会话构建失败时，自动回退同模型默认合法 ONNX 并产出诊断警告
    const fs::path repo_res = resolve_repo_resource_dir_ai_cfg();
    const fs::path real_reticle = repo_res / "model/coastal/reticle_cls.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(real_reticle)) {
        ScopedTempDir ort_tmp("ort_corrupt_fb");
        const fs::path ov_dir = ort_tmp.path / "overrides";
        // 带合法 protobuf 头但内部残缺，能通过魔数初筛但会被 OrtSession::load 拒收
        write_valid_onnx_stub(ov_dir / "model/coastal/reticle_cls_int8.onnx");

        petit::ResourceResolver ort_res(repo_res, ov_dir);
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(8, 0);
        opts.reticle_cls_precision = "int8";
        std::vector<std::string> warnings;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(ort_res, opts, &warnings));
        EXPECT_TRUE(bundle.reticle.ready());
        EXPECT_EQ(bundle.load_report().reticle.filename, std::string("reticle_cls.onnx"));
        EXPECT_EQ(bundle.load_report().reticle.resolved, petit::ModelPrecision::Fp32);
        EXPECT_TRUE(bundle.load_report().reticle.fell_back);
        EXPECT_EQ(bundle.load_report().reticle.fallback_reason, std::string("ort_load_failed"));
        EXPECT_TRUE(!warnings.empty());
    }
}

PETIT_TEST(SevenModelsLoadOptionsEnvAndVariantResolution) {
    ScopedEnvVar e1("PETIT_MODEL_PRECISION_COASTAL_SEG", "int8");
    ScopedEnvVar e2("PETIT_MODEL_PRECISION_FISH_DET", "fp32");
    ScopedEnvVar e3("PETIT_MODEL_PRECISION_RETICLE_CLS", "int8");
    ScopedEnvVar e4("PETIT_MODEL_PRECISION_INLAND_SEG", "int8");
    ScopedEnvVar e5("PETIT_MODEL_PRECISION_BEACH_SEG", "fp16");
    ScopedEnvVar e6("PETIT_MODEL_PRECISION_BEACHCOMBING_DET", "int8");
    ScopedEnvVar e7("PETIT_MODEL_PRECISION_BEACHCOMBING_DET_CROP", "fp32");

    const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/8);
    EXPECT_EQ(opts.coastal_seg_precision, std::string("int8"));
    EXPECT_EQ(opts.fish_det_precision, std::string("fp32"));
    EXPECT_EQ(opts.reticle_cls_precision, std::string("int8"));
    EXPECT_EQ(opts.inland_seg_precision, std::string("int8"));
    EXPECT_EQ(opts.beach_seg_precision, std::string("fp16"));
    EXPECT_EQ(opts.beachcombing_det_precision, std::string("int8"));
    EXPECT_EQ(opts.beachcombing_det_crop_precision, std::string("fp32"));
    EXPECT_TRUE(opts.enable_beach_seg);
    EXPECT_TRUE(opts.load_beachcombing_detectors);

    // 验证仓库内置的全部 7 组 FP32 + INT8 变体都能正确解析（含 beachcombing 兼容目录回退）
    const fs::path repo_res = resolve_repo_resource_dir_ai_cfg();
    if (fs::is_directory(repo_res / "model")) {
        petit::ResourceResolver resolver(repo_res, fs::path{});
        struct Entry {
            const char* dir;
            const char* stem;
        };
        const Entry kEntries[] = {
            {"coastal", "coastal_seg"},
            {"detect/fishing", "fish_det"},
            {"coastal", "reticle_cls"},
            {"inland", "inland_seg"},
            {"inland", "inland_seg_v4"},
            {"coastal", "beach_seg"},
            {"detect/beachcombing", "beachcombing_det"},
            {"detect/beachcombing", "beachcombing_det_crop"},
        };
        for (const auto& e : kEntries) {
            const auto v_fp32 = petit::resolve_model_variant(resolver, e.dir, e.stem, "fp32");
            EXPECT_FALSE(v_fp32.path.empty());
            EXPECT_EQ(v_fp32.filename, std::string(e.stem) + ".onnx");
            EXPECT_EQ(v_fp32.resolved, petit::ModelPrecision::Fp32);
            EXPECT_FALSE(v_fp32.fell_back);

            const auto v_int8 = petit::resolve_model_variant(resolver, e.dir, e.stem, "int8");
            EXPECT_FALSE(v_int8.path.empty());
            EXPECT_EQ(v_int8.filename, std::string(e.stem) + "_int8.onnx");
            EXPECT_EQ(v_int8.resolved, petit::ModelPrecision::Int8);
            EXPECT_FALSE(v_int8.fell_back);
        }
    }

    // 兼容旧 beachcombing 目录回退解析
    ScopedTempDir tmp("legacy_beach_dir");
    const fs::path legacy_res = tmp.path / "resource";
    write_valid_onnx_stub(legacy_res / "model/beachcombing/beach_seg.onnx");
    write_valid_onnx_stub(legacy_res / "model/beachcombing/beach_seg_int8.onnx");
    petit::ResourceResolver legacy_resolver(legacy_res, fs::path{});
    const auto v_legacy = petit::resolve_model_variant(
        legacy_resolver, "coastal", {"beachcombing"}, "beach_seg", "int8");
    EXPECT_EQ(v_legacy.filename, std::string("beach_seg_int8.onnx"));
    EXPECT_EQ(v_legacy.resolved, petit::ModelPrecision::Int8);
    EXPECT_FALSE(v_legacy.fell_back);

    // 验证 CoastalAiBundle 默认加载 v7，按需单实例切换 v6/v4（切换时释放旧实例），并在缺失时按 所选->v7->v6->v4 回退。
    if (fs::is_directory(repo_res / "model") && petit::OrtRuntime::instance().available()) {
        petit::ResourceResolver resolver(repo_res, fs::path{});
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(2, 1);
        opts.inland_seg_precision = "int8";
        opts.enable_beach_seg = false;
        opts.load_beachcombing_detectors = false;

        petit::CoastalAiBundle bundle;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts, nullptr));
        EXPECT_TRUE(bundle.inland_seg.ready());
        EXPECT_EQ(bundle.active_inland_version(), std::string("v7"));
        EXPECT_EQ(bundle.load_report().active_inland_version, std::string("v7"));
        // 宿主机 ORT 1.17.1 若不支持 int8 模型的 opset 5，则自动回退到同版本 fp32 模型。
        const bool v7_int8_ok = (bundle.load_report().inland_seg.filename == "inland_seg_v7_int8.onnx");
        EXPECT_TRUE(v7_int8_ok || bundle.load_report().inland_seg.filename == "inland_seg_v7.onnx");
        EXPECT_EQ(bundle.inland_seg.input_width(), petit::InlandSegmenterAI::kInputW);
        EXPECT_EQ(bundle.inland_seg.input_height(), petit::InlandSegmenterAI::kInputH);

        bool used_v4 = false;
        std::string active_ver;
        bool fell_back = false;
        const auto* seg_v7 = bundle.resolve_inland_segmenter("v7", &resolver, &used_v4, nullptr, &active_ver, &fell_back);
        EXPECT_EQ(seg_v7, &bundle.inland_seg);
        EXPECT_FALSE(used_v4);
        EXPECT_EQ(active_ver, std::string("v7"));
        EXPECT_FALSE(fell_back);

        const auto* seg_v6 = bundle.resolve_inland_segmenter("v6", &resolver, &used_v4, nullptr, &active_ver, &fell_back);
        EXPECT_EQ(seg_v6, &bundle.inland_seg);
        EXPECT_FALSE(used_v4);
        EXPECT_EQ(active_ver, std::string("v6"));
        EXPECT_FALSE(fell_back);
        EXPECT_TRUE(bundle.load_report().inland_seg.filename == "inland_seg_int8.onnx" ||
                    bundle.load_report().inland_seg.filename == "inland_seg.onnx");

        const auto* seg_v4 = bundle.resolve_inland_segmenter("v4", &resolver, &used_v4, nullptr, &active_ver, &fell_back);
        EXPECT_EQ(seg_v4, &bundle.inland_seg);
        EXPECT_TRUE(used_v4);
        EXPECT_EQ(active_ver, std::string("v4"));
        EXPECT_FALSE(fell_back);
        EXPECT_EQ(bundle.inland_seg.input_width(), petit::InlandSegmenterAI::kV4InputW);
        EXPECT_EQ(bundle.inland_seg.input_height(), petit::InlandSegmenterAI::kV4InputH);
        EXPECT_TRUE(bundle.load_report().inland_seg.filename == "inland_seg_v4_int8.onnx" ||
                    bundle.load_report().inland_seg.filename == "inland_seg_v4.onnx");
        if (bundle.load_report().inland_seg.filename == "inland_seg_v4_int8.onnx") {
            EXPECT_EQ(bundle.load_report().inland_seg.resolved, petit::ModelPrecision::Int8);
        }

        petit::Image frame(640, 360, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(140, 110, 60);
        const auto out_v4 = seg_v4->segment(frame.view(), 640, 360);
        EXPECT_TRUE(out_v4.has_value());
        EXPECT_TRUE(out_v4->from_onnx);
        EXPECT_EQ(out_v4->num_classes, 3);
        EXPECT_EQ(out_v4->grid_width, petit::InlandSegmenterAI::kV4InputW);
        EXPECT_EQ(out_v4->grid_height, petit::InlandSegmenterAI::kV4InputH);
        EXPECT_TRUE(out_v4->soil_mask.empty());

        // 切回 v7，验证单实例回切与 4 类输出。
        const auto* seg_v7_again = bundle.resolve_inland_segmenter("v7", &resolver, &used_v4, nullptr, &active_ver, &fell_back);
        EXPECT_EQ(seg_v7_again, &bundle.inland_seg);
        EXPECT_FALSE(used_v4);
        EXPECT_EQ(active_ver, std::string("v7"));
        EXPECT_FALSE(fell_back);
        const auto out_v7 = seg_v7_again->segment(frame.view(), 640, 360);
        EXPECT_TRUE(out_v7.has_value());
        EXPECT_EQ(out_v7->num_classes, 4);

        // 缺失 v7 时自动回退 v6，并报告 fell_back=true。
        const fs::path v6_only_root = tmp.path / "inland_v6_fallback";
        fs::create_directories(v6_only_root / "model/inland");
        fs::copy_file(repo_res / "model/inland/inland_seg_int8.onnx",
                      v6_only_root / "model/inland/inland_seg_int8.onnx",
                      fs::copy_options::overwrite_existing);
        fs::copy_file(repo_res / "model/inland/inland_seg.onnx",
                      v6_only_root / "model/inland/inland_seg.onnx",
                      fs::copy_options::overwrite_existing);
        petit::ResourceResolver v6_resolver(v6_only_root, fs::path{});
        petit::CoastalAiBundle fb_bundle;
        std::vector<std::string> fb_warns;
        EXPECT_TRUE(fb_bundle.load_from_resolver_with_options(v6_resolver, opts, &fb_warns));
        EXPECT_EQ(fb_bundle.active_inland_version(), std::string("v6"));
        EXPECT_TRUE(fb_bundle.load_report().inland_seg.fell_back);
        EXPECT_FALSE(fb_warns.empty());
    }
}
