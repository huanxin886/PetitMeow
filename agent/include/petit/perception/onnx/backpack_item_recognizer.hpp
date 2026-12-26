#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/image.hpp"
#include "petit/ncnn_session.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/types.hpp"

namespace petit {

namespace perception::onnx {
class VisionTelemetryObserver;
} // namespace perception::onnx

// 与模型 quality[5] 输出严格 1:1 映射：
// 0=Normal(白/普通), 1=Blue(蓝/绿/青品质), 2=Purple(紫), 3=Gold(金), 4=Radiant(炫彩/棱彩)。
enum class BackpackItemRarity : std::uint8_t {
    Normal = 0,
    Blue = 1,
    Purple = 2,
    Gold = 3,
    Radiant = 4,
    Unknown = 255,
};

[[nodiscard]] const char* backpack_rarity_to_string(BackpackItemRarity rarity) noexcept;

enum class BackpackMatchConfidence : std::uint8_t {
    Empty = 0,     // 空格预检命中（跳过神经网络推理）
    High = 1,      // 满足开放集 top1 余弦与 margin 双门限
    Uncertain = 2, // 低于阈值或 margin 不足，上层可无感回退传统视觉/OCR
};

[[nodiscard]] const char* backpack_confidence_to_string(BackpackMatchConfidence confidence) noexcept;

// 模型 state[4] 输出经 sigmoid 后的格位状态概率：
// 0=selected, 1=cooldown, 2=new_badge, 3=special_badge(sparkle_badge)。
struct BackpackSlotState {
    float selected_prob = 0.0f;
    float cooldown_prob = 0.0f;
    float new_badge_prob = 0.0f;
    float special_badge_prob = 0.0f;
};

// 单次前向提取的 128-D L2 归一化特征与品质/状态头结果（可供 FlowerVision 等独立原型库直接复用）。
struct BackpackSlotEmbedding {
    static constexpr int kEmbedDim = 128;
    static constexpr int kNumRarities = 5;

    std::array<float, kEmbedDim> emb{};
    BackpackItemRarity rarity = BackpackItemRarity::Normal;
    std::array<float, kNumRarities> rarity_probs{};
    BackpackSlotState state{};
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    double infer_ms = 0.0;
};

// 与 BPBK 原型库行号 1:1 对齐的物品目录元数据。
struct BackpackCatalogEntry {
    int class_index = -1;
    int item_id = 0;
    std::string template_id;
    std::string canonical_name;
    std::string bpp_tab;
    bool is_card = false;
};

// 背包/格位扫描与原型库匹配选项。
struct BackpackScanOptions {
    // 开放集高置信门限（v3.1 eval: unseen_p95=0.814, known_hard p05_margin=0.243）。
    float min_top1_cos = 0.82f;
    float min_margin = 0.08f;
    // 可选按 bpp_tab 过滤（如 "Creatures" / "Consumables" / "Planting"）；tabs 非空时优先生效。
    std::string tab;
    std::vector<std::string> tabs;
    // 过滤卡片类物品（DIYCard / RecipeCard，is_card == true）。
    bool exclude_cards = false;
    // 跳过空格像素预检（调用方已知非空或需强制推理时设为 true）。
    bool skip_empty_check = false;
    // 空格预检中心区域灰度 5%-95% 极差与色度标准差阈值（两者均低于阈值判 Empty）。
    float empty_luma_range_thr = 12.0f;
    float empty_chroma_std_thr = 5.5f;
};

struct BackpackBankMatch {
    int top1_index = -1;
    int top2_index = -1;
    float top1_cos = -1.0f;
    float top2_cos = -1.0f;
    float margin = 0.0f;
    BackpackMatchConfidence confidence = BackpackMatchConfidence::Uncertain;
    int item_id = 0;
    std::string template_id;
    std::string canonical_name;
    std::string bpp_tab;
    bool is_card = false;
};

struct BackpackSlotPrediction {
    Rect roi{};
    BackpackMatchConfidence confidence = BackpackMatchConfidence::Uncertain;
    int class_index = -1;
    int top2_class_index = -1;
    int item_id = 0;
    std::string template_id;
    std::string canonical_name;
    std::string bpp_tab;
    bool is_card = false;
    float top1_cos = -1.0f;
    float top2_cos = -1.0f;
    float margin = 0.0f;
    BackpackItemRarity rarity = BackpackItemRarity::Unknown;
    std::array<float, 5> rarity_probs{};
    BackpackSlotState state{};
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    double infer_ms = 0.0;

    [[nodiscard]] bool is_empty() const noexcept { return confidence == BackpackMatchConfidence::Empty; }
    [[nodiscard]] bool is_high_confidence() const noexcept { return confidence == BackpackMatchConfidence::High; }
};

// 背包识别器零锁累计运行统计快照（用于动作退出级诊断汇总，跨动作由上层做饱和差分）。
struct BackpackRecognizerStats {
    std::uint64_t empty_count = 0;
    std::uint64_t high_count = 0;
    std::uint64_t uncertain_count = 0;
    std::uint64_t failure_count = 0;
    std::uint64_t circuit_open_trips = 0;
    double margin_sum = 0.0;
    std::uint64_t margin_samples = 0;
    bool circuit_open = false;
};

// 通用 BPBK v1 原型向量库与紧凑目录索引（同时服务 4,043+ 类背包物品与 186 类花朵建筑栏）：
// - 加载期完成 IEEE-754 FP16 -> L2 归一化连续 FP32 矩阵解包与 tab/card 整数预索引；
// - 查询期纯连续 FP32 点积循环（零堆分配、SIMD 友好），支持 tab 过滤、卡片过滤、别名归一化与食材词元反查。
class BackpackPrototypeBank {
public:
    static constexpr std::uint32_t kFormatVersion = 1u;
    static constexpr int kEmbedDim = 128;

    BackpackPrototypeBank() = default;

    // IEEE-754 binary16 <-> float32 精确位级转换（完整覆盖正负零、次正规数、正规数与 Inf/NaN）。
    [[nodiscard]] static float fp16_to_fp32(std::uint16_t bits) noexcept;
    [[nodiscard]] static std::uint16_t fp32_to_fp16(float value) noexcept;

    // 统一物品名归一化（去首尾空白 + 繁简/地区菜谱归一 + ASCII 小写），供别名与名称匹配共享。
    [[nodiscard]] static std::string normalize_item_name(std::string_view name);

    [[nodiscard]] Result<void> load_bank_bytes(std::span<const std::uint8_t> bytes);
    [[nodiscard]] Result<void> load_bank_file(const std::filesystem::path& bank_path);
    [[nodiscard]] Result<void> load_catalog_json(std::string_view json_text);
    [[nodiscard]] Result<void> load_catalog_file(const std::filesystem::path& catalog_path);
    [[nodiscard]] Result<void> load(const std::filesystem::path& bank_path,
                                    const std::filesystem::path& catalog_path = {});

    void reset() noexcept;

    [[nodiscard]] bool loaded() const noexcept {
        return num_classes_ > 0 &&
               prototypes_.size() == static_cast<std::size_t>(num_classes_) * static_cast<std::size_t>(kEmbedDim);
    }
    [[nodiscard]] bool has_catalog() const noexcept { return catalog_loaded_; }
    [[nodiscard]] int num_classes() const noexcept { return num_classes_; }
    [[nodiscard]] const BackpackCatalogEntry* entry(int class_index) const noexcept;
    [[nodiscard]] const float* prototype_row(int class_index) const noexcept;

    // 对已 L2 归一化的 128-D 特征执行余弦近邻检索与开放集置信度门控。
    [[nodiscard]] BackpackBankMatch match(const float* emb128, const BackpackScanOptions& opts = {}) const;

    // 解析目录别名（支持精确键与繁简归一键，带防环跳数上限）；未命中时返回去首尾空白的原串。
    [[nodiscard]] std::string resolve_alias(std::string_view name) const;
    // 判断预测名与查询名在经别名解析与繁简/菜谱归一后是否等价。
    [[nodiscard]] bool names_match(std::string_view predicted, std::string_view query) const;
    // 反查某个规范物品名（或别名）对应的全部烹饪食材 token（如 "苹果" -> ["apple", ...]）。
    [[nodiscard]] std::vector<std::string> resolve_ingredient_tokens(std::string_view canonical_name) const;
    // 正查某个烹饪食材 token 覆盖的全部规范物品名列表（如 "apple" -> ["苹果"]）。
    [[nodiscard]] std::vector<std::string> names_for_ingredient_token(std::string_view token) const;

private:
    std::uint16_t find_tab_id(std::string_view tab) const noexcept;

    int num_classes_ = 0;
    bool catalog_loaded_ = false;
    std::vector<float> prototypes_; // 连续行主序 num_classes_ * 128，逐行 L2 归一化
    std::vector<BackpackCatalogEntry> entries_;
    std::vector<std::uint16_t> entry_tab_ids_;
    std::vector<std::uint8_t> entry_is_card_;
    std::unordered_map<std::string, std::uint16_t> tab_name_to_id_;
    std::unordered_map<std::string, std::string> aliases_exact_;
    std::unordered_map<std::string, std::string> aliases_norm_;
    std::unordered_map<std::string, std::vector<std::string>> token_to_names_;
    std::unordered_map<std::string, std::vector<std::string>> name_to_tokens_;
};

// 共享 L1 背包物品识别引擎（MobileNetV4-Conv-Small 96x96 -> emb[128] + quality[5] + state[4]）：
// - 双轨推理（NCNN ARM64 FP16->FP32-safe 自检探针 / ORT INT8&FP32），单次前向提取全部三头输出；
// - 内置 3 连败会话级熔断器，连续推理失败或 NaN/退化范数时自动开路，令调用方零损耗回退传统逻辑；
// - 暴露 extract_embedding 供花朵建筑栏等外部 BackpackPrototypeBank 复用同一神经网络主干。
class BackpackItemRecognizer {
public:
    static constexpr int kInputW = 96;
    static constexpr int kInputH = 96;
    static constexpr int kEmbedDim = BackpackPrototypeBank::kEmbedDim;
    static constexpr int kNumRarities = 5;
    static constexpr int kNumStates = 4;
    static constexpr int kCircuitBreakerThreshold = 3;

    using TestInferHook = std::function<bool(const float* input_nchw,
                                             std::vector<float>& emb_out,
                                             std::vector<float>& quality_out,
                                             std::vector<float>& state_out,
                                             std::string& err_out)>;

    BackpackItemRecognizer() = default;
    BackpackItemRecognizer(const BackpackItemRecognizer&) = delete;
    BackpackItemRecognizer& operator=(const BackpackItemRecognizer&) = delete;
    BackpackItemRecognizer(BackpackItemRecognizer&& other) noexcept;
    BackpackItemRecognizer& operator=(BackpackItemRecognizer&& other) noexcept;

    bool load_ncnn(const std::filesystem::path& param_path,
                   const std::filesystem::path& bin_path,
                   int intra_threads = 2,
                   std::string* err_out = nullptr);

    bool load_onnx(const std::filesystem::path& model_path,
                   int intra_threads = 2,
                   std::string* err_out = nullptr,
                   InferenceEp ep = InferenceEp::Auto);

    bool load_bank(const std::filesystem::path& bank_path,
                   const std::filesystem::path& catalog_path = {},
                   std::string* err_out = nullptr);

    void set_bank(BackpackPrototypeBank bank);
    [[nodiscard]] const BackpackPrototypeBank& bank() const noexcept { return bank_; }

    void reset() noexcept;
    void reset_circuit_breaker() noexcept;

    [[nodiscard]] bool model_ready() const noexcept {
        return ncnn_session_.loaded() || ort_session_.loaded() || static_cast<bool>(test_infer_hook_);
    }
    [[nodiscard]] bool bank_ready() const noexcept { return bank_.loaded(); }
    [[nodiscard]] bool ready() const noexcept { return model_ready() && bank_ready(); }
    [[nodiscard]] bool using_ncnn() const noexcept { return ncnn_session_.loaded(); }
    [[nodiscard]] bool circuit_open() const noexcept { return circuit_open_.load(std::memory_order_acquire); }
    [[nodiscard]] int consecutive_failures() const noexcept {
        return consecutive_failures_.load(std::memory_order_acquire);
    }
    [[nodiscard]] BackpackRecognizerStats stats() const noexcept;
    [[nodiscard]] int intra_threads() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.intra_threads() : ort_session_.intra_threads();
    }
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept {
        return ncnn_session_.loaded() ? ncnn_session_.active_ep() : ort_session_.active_ep();
    }

    void set_outcome_hook(OrtSession::OutcomeHook hook, void* ctx) noexcept {
        ncnn_session_.set_outcome_hook(hook, ctx);
        ort_session_.set_outcome_hook(hook, ctx);
    }
    void set_telemetry_observer(perception::onnx::VisionTelemetryObserver* observer) noexcept {
        telemetry_observer_ = observer;
    }

    // 供花朵建筑栏等外部原型库上报匹配结果至统一视觉遥测（关闭态仅一次原子读取即返回，不抛出异常）。
    void observe_external_bank_match(const BackpackSlotEmbedding& emb,
                                     const BackpackBankMatch& match,
                                     const char* sub_source) const noexcept;

    // 仅供离线单测注入伪推理桩以端到端覆盖熔断与后处理分支（生产路径永不设置，零运行时开销）。
    void set_infer_hook_for_test(TestInferHook hook);

    // 核心查询接口：任一模型/熔断/推理异常均返回 std::nullopt，供调用方安全回退传统路径。
    [[nodiscard]] std::optional<BackpackSlotEmbedding> extract_embedding(
        const ImageView& bgr_frame,
        const Rect& crop_roi) const;

    [[nodiscard]] std::optional<BackpackSlotPrediction> classify_crop(
        const ImageView& bgr_frame,
        const Rect& crop_roi,
        const BackpackScanOptions& opts = {}) const;

    [[nodiscard]] std::optional<std::vector<BackpackSlotPrediction>> scan_slots(
        const ImageView& bgr_frame,
        const std::vector<Rect>& slot_rois,
        const BackpackScanOptions& opts = {}) const;

    // 将任意非正方形格位/卡片（如格连卖鱼 79x122、菜谱卡 120x142）按比例裁出无畸变正方形图标框。
    [[nodiscard]] static Rect make_square_icon_crop(const Rect& cell_rect,
                                                    double center_y_bias = 0.5,
                                                    double scale = 0.92) noexcept;

    // 轻量空格预检：基于中心 60% 区域灰度 5%-95% 极差与色度标准差识别纯色空格。
    [[nodiscard]] static bool is_slot_likely_empty(const ImageView& bgr_frame,
                                                   const Rect& crop_roi,
                                                   float luma_range_thr = 12.0f,
                                                   float chroma_std_thr = 5.5f) noexcept;

    // 纯函数后处理：校验有限性、重做 L2 归一化（拒绝 norm < 1e-3）、quality softmax 与 state sigmoid。
    [[nodiscard]] static bool parse_outputs(std::span<const float> emb_raw,
                                            std::span<const float> quality_logits,
                                            std::span<const float> state_logits,
                                            BackpackSlotEmbedding& out) noexcept;

private:
    void record_inference_failure(std::string_view reason) const noexcept;
    void record_inference_success() const noexcept;

    NcnnSession ncnn_session_;
    OrtSession ort_session_;
    BackpackPrototypeBank bank_;
    std::string input_tensor_name_ = "input";
    std::array<std::string, 3> output_tensor_names_ = {"emb", "quality", "state"};
    perception::onnx::VisionTelemetryObserver* telemetry_observer_ = nullptr;
    TestInferHook test_infer_hook_;
    mutable std::atomic<int> consecutive_failures_{0};
    mutable std::atomic<bool> circuit_open_{false};
    mutable std::atomic<bool> circuit_logged_{false};
    mutable std::atomic<std::uint64_t> empty_count_{0};
    mutable std::atomic<std::uint64_t> high_count_{0};
    mutable std::atomic<std::uint64_t> uncertain_count_{0};
    mutable std::atomic<std::uint64_t> failure_count_{0};
    mutable std::atomic<std::uint64_t> circuit_open_trips_{0};
    // 以定点数微单位（clamp(margin, 0.0, 2.0) * 1e6）累加，避免 32 位 ARM 上 std::atomic<double> 非 lock-free 问题。
    mutable std::atomic<std::uint64_t> margin_micro_sum_{0};
    mutable std::atomic<std::uint64_t> margin_samples_{0};
};

} // namespace petit
