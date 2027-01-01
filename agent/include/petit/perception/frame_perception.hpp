#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/image.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/types.hpp"

namespace petit {
class CoordMapper;
class FoodVision;
} // namespace petit

namespace petit::perception {

// ---- 供 L2 对话/弹窗/HUD/工具/食物服务复用的轻量只读结构化感知槽位 ----

struct DialoguePerception {
    bool has_cream_bubble = false;
    bool has_dark_broadcast = false;
    bool has_dialogue_hit = false;
    Point advance_pt{};
    std::vector<Rect> choice_pills;
    double confidence = 0.0;
};

struct OverlayPerception {
    bool incoming_call_detected = false;
    Point incoming_call_hangup{};
    Point incoming_call_answer{};
    bool friend_summary_detected = false;
    Point friend_summary_close{};
    double friend_summary_score = 0.0;
    bool has_blocking_modal = false;
    bool has_monthly_card_popup = false;
    bool has_battle_pass_popup = false;
    bool has_payment_risk = false;
    std::string detected_kind;
};

struct HudPerception {
    bool is_main_world_hud = false;
    bool is_idle_hud = false;
    bool is_phone_menu_open = false;
    std::string matched_hud_label;
};

struct ToolPerception {
    bool rod_equipped = false;
    bool axe_ready = false;
    bool catch_icon_visible = false;
    double match_score = 0.0;
    Point action_pt{};
};

struct FoodPerception {
    bool hud_visible = false;
    bool hunger_zero = false;
    bool low_stamina_toast = false;
    bool food_configured = false;
    bool food_slot_visible = false;
    bool food_bag_open = false;
    double zero_score = 0.0;
    double toast_score = 0.0;
};

// 缓存命中与内存复用观测统计（供单测精确断言及遥测诊断使用）。
struct FramePerceptionStats {
    std::uint64_t frame_resets = 0;
    std::uint64_t resize_cache_hits = 0;
    std::uint64_t resize_cache_misses = 0;
    std::uint64_t resize_buffer_reuses = 0;
    std::uint64_t ocr_cache_hits = 0;
    std::uint64_t ocr_cache_misses = 0;
    std::uint64_t slot_cache_hits = 0;
    std::uint64_t slot_cache_misses = 0;

    [[nodiscard]] std::uint64_t cache_hits() const noexcept {
        return resize_cache_hits + ocr_cache_hits + slot_cache_hits;
    }

    [[nodiscard]] std::uint64_t cache_misses() const noexcept {
        return resize_cache_misses + ocr_cache_misses + slot_cache_misses;
    }
};

// L1 单帧按需懒求值感知缓存（纯只读、零触控）：
// - 严禁预跑任何未请求的降采样/OCR/视觉检测；
// - 换帧时自动失效所有逻辑槽位，同时保留降采样底层字节缓冲供下帧零分配复用；
// - 使用 std::deque 保持同帧内多尺寸降采样 ImageView 与 OCR 视图地址稳定不悬空。
class FramePerception {
public:
    // 统一单帧缓存校验键（含 frame_resets，供 L2 DialogueService / OverlayGuard / ToolService 共用）。
    struct FrameKey {
        std::uint64_t resets = 0;
        std::uint64_t frame_id = 0;
        const std::uint8_t* data_ptr = nullptr;
        int width = 0;
        int height = 0;
        int stride = 0;

        [[nodiscard]] bool valid() const noexcept {
            return data_ptr != nullptr && width > 0 && height > 0;
        }

        bool operator==(const FrameKey&) const noexcept = default;
    };

    FramePerception() = default;
    ~FramePerception() = default;

    FramePerception(const FramePerception&) = delete;
    FramePerception& operator=(const FramePerception&) = delete;
    FramePerception(FramePerception&&) = default;
    FramePerception& operator=(FramePerception&&) = default;

    // 绑定新一帧并按帧标识（frame_id + 源图指针/宽高/通道/步长）决定是否失效缓存。
    // - frame_id != 0 且帧标识与源图视图完全一致时幂等保留缓存，返回 false；
    // - frame_id == 0（未分配帧号）或任一帧标识变化时立即失效缓存，返回 true。
    bool reset_for_frame(const ImageView& frame, std::uint64_t frame_id);

    // 结合跨桥 FrameStamp 绑定新一帧：仅当 stamp 已知且 (generation, frame_seq, monotonic_ns)
    // 及源图指针/尺寸全部一致时视为同帧，否则立即失效旧缓存。
    bool reset_for_frame(const ImageView& frame, const FrameStamp& stamp);

    // 清空当前帧全部缓存有效位（保留底层降采样缓冲容量以便下帧复用）。
    void invalidate() noexcept;

    // 解除当前帧非拥有视图绑定并失效槽位（保留底层降采样与 OCR 堆缓冲供下帧零分配复用），
    // 适合循环单拍结束或原地覆写 Image 前调用，杜绝长生命周期 FramePerception 残留悬空 ImageView。
    void detach_frame() noexcept;

    // 彻底释放底层降采样与 OCR 缓冲内存并解除帧绑定（适合任务退出/空闲释放）。
    void release_buffers() noexcept;

    [[nodiscard]] bool has_frame() const noexcept { return bound_ && !frame_.empty(); }
    [[nodiscard]] const ImageView& frame() const noexcept { return frame_; }
    [[nodiscard]] std::uint64_t frame_id() const noexcept { return identity_.frame_id; }
    [[nodiscard]] const FrameStamp& frame_stamp() const noexcept { return identity_.stamp; }
    [[nodiscard]] const FramePerceptionStats& stats() const noexcept { return stats_; }
    [[nodiscard]] FrameKey frame_key() const noexcept {
        return FrameKey{
            stats_.frame_resets,
            identity_.frame_id,
            frame_.data(),
            frame_.width(),
            frame_.height(),
            frame_.stride(),
        };
    }
    void reset_stats() noexcept { stats_ = FramePerceptionStats{}; }

    // 槽位 A：单帧面积加权降采样缓存（复用 common::resize_area_u8 与内部字节缓冲）。
    // 同帧多次请求相同 (dst_w, dst_h) 零拷贝返回缓存 ImageView；不同尺寸各自独立缓存。
    // 返回的 ImageView 在当前帧有效期内（下次 reset_for_frame/invalidate/release_buffers 前）保持稳定有效。
    [[nodiscard]] Result<ImageView> get_resized_area(int dst_w, int dst_h);

    // 槽位 B：单帧 ROI OCR 缓存（同帧相同 ROI 或 tolerance_px 邻域内仅触发 1 次 OCR）。
    // 返回值语义安全（无悬空风险）；若需零拷贝只读遍历可用 get_ocr_roi_view。
    template <OcrProviderLike OcrProvider>
    [[nodiscard]] Result<std::vector<OcrHit>> get_ocr_roi(OcrProvider& ocr,
                                                          const Rect& roi,
                                                          int tolerance_px = 0,
                                                          const OcrOptions& options = {}) {
        auto view_res = get_ocr_roi_view(ocr, roi, tolerance_px, options);
        if (!view_res.ok()) {
            return Result<std::vector<OcrHit>>::failure(view_res.code, std::move(view_res.error));
        }
        return Result<std::vector<OcrHit>>::success(
            std::vector<OcrHit>(view_res.value.begin(), view_res.value.end()));
    }

    template <OcrProviderLike OcrProvider>
    [[nodiscard]] Result<std::vector<OcrHit>> get_ocr_roi(OcrProvider* ocr,
                                                          const Rect& roi,
                                                          int tolerance_px = 0,
                                                          const OcrOptions& options = {}) {
        if (ocr == nullptr) {
            return Result<std::vector<OcrHit>>::failure(
                ErrorCode::EnvRuntimeUnavailable,
                "frame_perception: ocr provider is null");
        }
        return get_ocr_roi(*ocr, roi, tolerance_px, options);
    }

    template <OcrProviderLike OcrProvider>
    [[nodiscard]] Result<std::span<const OcrHit>> get_ocr_roi_view(OcrProvider& ocr,
                                                                   const Rect& roi,
                                                                   int tolerance_px = 0,
                                                                   const OcrOptions& options = {}) {
        const auto clamped_res = prepare_ocr_roi(roi);
        if (!clamped_res.ok()) {
            return Result<std::span<const OcrHit>>::failure(clamped_res.code, clamped_res.error);
        }
        const Rect clamped = clamped_res.value;
        if (const auto* cached = lookup_ocr_roi_cache(clamped, tolerance_px, options); cached != nullptr) {
            ++stats_.ocr_cache_hits;
            return Result<std::span<const OcrHit>>::success(
                std::span<const OcrHit>(cached->data(), cached->size()));
        }
        ++stats_.ocr_cache_misses;
        // 标记正在执行底层 OCR 拉取，避免底层 Provider（如 MaaOcrProvider）反查同帧
        // ScopedFramePerception 时产生二次计数或重复写入同一 ROI 槽位。
        struct ScopedFetchFlag {
            bool& flag;
            explicit ScopedFetchFlag(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedFetchFlag() noexcept { flag = false; }
        } fetch_guard(in_ocr_fetch_);
        std::vector<OcrHit> hits;
        if constexpr (OcrOptionsProviderLike<OcrProvider>) {
            hits = ocr.recognize(frame_, clamped, options);
        } else {
            hits = ocr.recognize(frame_, clamped);
        }
        const auto& stored = store_ocr_roi_cache(clamped, std::move(hits), options);
        return Result<std::span<const OcrHit>>::success(
            std::span<const OcrHit>(stored.data(), stored.size()));
    }

    // 供底层 OCR Provider（如 MaaOcrProvider::recognize）自动接通同帧 ROI 缓存：
    // - 命中时直接返回缓存结果并累加 ocr_cache_hits，同帧零重复调用 PP-OCRv6；
    // - 若当前正处于 get_ocr_roi_view 内部穿透拉取期，自动旁路以避免重入双计数；
    // - 严格隔离不同 OcrOptions（only_rec / model），防止同 ROI 不同模式串读。
    [[nodiscard]] const std::vector<OcrHit>* try_hit_ocr_roi_cache(const Rect& roi,
                                                                   int tolerance_px = 0,
                                                                   const OcrOptions& options = {}) noexcept;
    void record_external_ocr_roi_result(const Rect& roi,
                                        std::vector<OcrHit> hits,
                                        const OcrOptions& options = {});

    // 槽位 C：轻量结构化感知槽位（严格懒求值，仅在请求时执行一次 compute 并缓存至换帧；
    // 调用方应先 reset_for_frame 绑定有效帧，未绑定时 compute 将收到空 ImageView）。
    [[nodiscard]] const std::optional<DialoguePerception>& cached_dialogue() const noexcept {
        return dialogue_slot_;
    }
    void store_dialogue(DialoguePerception value) { dialogue_slot_ = std::move(value); }
    template <typename ComputeFn>
    [[nodiscard]] const DialoguePerception& get_or_compute_dialogue(ComputeFn&& compute) {
        return get_or_compute_slot(dialogue_slot_, std::forward<ComputeFn>(compute));
    }

    [[nodiscard]] const std::optional<OverlayPerception>& cached_overlay() const noexcept {
        return overlay_slot_;
    }
    void store_overlay(OverlayPerception value) { overlay_slot_ = std::move(value); }
    template <typename ComputeFn>
    [[nodiscard]] const OverlayPerception& get_or_compute_overlay(ComputeFn&& compute) {
        return get_or_compute_slot(overlay_slot_, std::forward<ComputeFn>(compute));
    }

    [[nodiscard]] const std::optional<HudPerception>& cached_hud() const noexcept {
        return hud_slot_;
    }
    void store_hud(HudPerception value) { hud_slot_ = std::move(value); }
    template <typename ComputeFn>
    [[nodiscard]] const HudPerception& get_or_compute_hud(ComputeFn&& compute) {
        return get_or_compute_slot(hud_slot_, std::forward<ComputeFn>(compute));
    }

    [[nodiscard]] const std::optional<ToolPerception>& cached_tool() const noexcept {
        return tool_slot_;
    }
    void store_tool(ToolPerception value) { tool_slot_ = std::move(value); }
    template <typename ComputeFn>
    [[nodiscard]] const ToolPerception& get_or_compute_tool(ComputeFn&& compute) {
        return get_or_compute_slot(tool_slot_, std::forward<ComputeFn>(compute));
    }

    [[nodiscard]] const std::optional<FoodPerception>& cached_food() const noexcept {
        return food_slot_;
    }
    void store_food(FoodPerception value) { food_slot_ = std::move(value); }
    template <typename ComputeFn>
    [[nodiscard]] const FoodPerception& get_or_compute_food(ComputeFn&& compute) {
        return get_or_compute_slot(food_slot_, std::forward<ComputeFn>(compute));
    }

    // 槽位 D（PR #1742）：单帧便携餐食包/普通背包打开态布尔缓存，同帧跨调用零重复模板匹配。
    [[nodiscard]] const std::optional<bool>& cached_food_bag_open() const noexcept {
        return food_bag_open_slot_;
    }
    void store_food_bag_open(bool value) noexcept { food_bag_open_slot_ = value; }
    [[nodiscard]] bool get_or_compute_food_bag_open(const ImageView& frame,
                                                    const FoodVision& fv);
    [[nodiscard]] bool get_or_compute_food_bag_open(const ImageView& frame,
                                                    const FoodVision& fv,
                                                    const CoordMapper& mapper);
    template <typename ComputeFn>
    [[nodiscard]] bool get_or_compute_food_bag_open(ComputeFn&& compute) {
        return get_or_compute_slot(food_bag_open_slot_, std::forward<ComputeFn>(compute));
    }

    [[nodiscard]] std::size_t active_resize_count() const noexcept;
    [[nodiscard]] std::size_t active_ocr_count() const noexcept { return active_ocr_count_; }

private:
    struct FrameIdentity {
        std::uint64_t frame_id = 0;
        const std::uint8_t* data_ptr = nullptr;
        int width = 0;
        int height = 0;
        int channels = 0;
        int stride = 0;
        bool has_stamp = false;
        FrameStamp stamp{};
    };

    struct ResizeSlot {
        int width = 0;
        int height = 0;
        int channels = 0;
        bool valid_for_frame = false;
        std::vector<std::uint8_t> buffer;
    };

    struct OcrSlot {
        Rect roi{};
        bool only_rec = false;
        std::string model;
        std::vector<OcrHit> hits;
    };

    static constexpr std::size_t kMaxResizePoolSlots = 8;
    static constexpr std::size_t kMaxOcrPoolSlots = 32;

    void clear_frame_slots() noexcept;
    [[nodiscard]] Result<Rect> prepare_ocr_roi(const Rect& roi) const;
    [[nodiscard]] const std::vector<OcrHit>* lookup_ocr_roi_cache(const Rect& clamped_roi,
                                                                  int tolerance_px,
                                                                  const OcrOptions& options = {}) const noexcept;
    [[nodiscard]] const std::vector<OcrHit>& store_ocr_roi_cache(const Rect& clamped_roi,
                                                                 std::vector<OcrHit> hits,
                                                                 const OcrOptions& options = {});

    template <typename T, typename ComputeFn>
    const T& get_or_compute_slot(std::optional<T>& slot, ComputeFn&& compute) {
        if (slot.has_value()) {
            ++stats_.slot_cache_hits;
            return *slot;
        }
        ++stats_.slot_cache_misses;
        if constexpr (std::invocable<ComputeFn, const ImageView&>) {
            slot.emplace(std::forward<ComputeFn>(compute)(frame_));
        } else {
            slot.emplace(std::forward<ComputeFn>(compute)());
        }
        return *slot;
    }

    bool bound_ = false;
    ImageView frame_{};
    FrameIdentity identity_{};
    FramePerceptionStats stats_{};

    std::deque<ResizeSlot> resize_slots_;
    std::deque<OcrSlot> ocr_slots_;
    std::size_t active_ocr_count_ = 0;
    bool in_ocr_fetch_ = false;

    std::optional<DialoguePerception> dialogue_slot_;
    std::optional<OverlayPerception> overlay_slot_;
    std::optional<HudPerception> hud_slot_;
    std::optional<ToolPerception> tool_slot_;
    std::optional<FoodPerception> food_slot_;
    std::optional<bool> food_bag_open_slot_;
};

// ============================================================================
// 跨帧 ROI 像素感知指纹短路缓存（L1 通用组件，供 MaaOcrProvider 跳过静态重复 PP-OCRv6）
// ============================================================================

// 16x16 密集灰度均值 + 极差跨度缩略指纹（Q4 定点精度 0..4080，分辨率 1/16 灰阶，零堆分配）。
// 兼顾全屏/面板内细笔画 1-2 位数字变化检出（步长封顶 <=4px + 极差守卫）与全局 ±1 灰阶抗微扰。
struct OcrRoiFingerprint {
    static constexpr int kGridW = 16;
    static constexpr int kGridH = 16;
    static constexpr std::size_t kCellCount = static_cast<std::size_t>(kGridW * kGridH);

    std::array<std::uint16_t, kCellCount> cells_q4{};
    std::array<std::uint8_t, kCellCount> cell_span_u8{};
    int width = 0;
    int height = 0;
    bool valid = false;
};

struct OcrRoiDiffMetrics {
    double mad = 255.0;           // 全 256 格平均绝对灰阶差 [0..255]
    double max_cell_diff = 255.0; // 单格最大绝对灰阶均值差 [0..255]（防范局部单字/数字变化被全 ROI 稀释）
    double max_span_diff = 255.0; // 单格最大亮暗极差跳变 [0..255]（防范细笔画/反色字均值抵消漏判）
};

struct OcrRoiCacheConfig {
    std::size_t max_slots = 32u;
    double ttl_s = 2.5;
    double max_mad = 1.2;
    double max_cell_diff = 6.0;
    double max_span_diff = 18.0;
};

struct OcrRoiCacheStats {
    std::uint64_t lookups = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t ttl_expirations = 0;
    std::uint64_t evictions = 0;
};

// 直接在只读 frame 视图的 clamped_roi 子区域计算 8x8 灰度均值指纹（每格自适应子采样，零堆分配，< 0.01ms）。
[[nodiscard]] OcrRoiFingerprint compute_ocr_roi_fingerprint(const ImageView& frame,
                                                            const Rect& clamped_roi) noexcept;

// 计算两个 8x8 灰度指纹的全 ROI 平均绝对差与单格最大绝对差；尺寸不一致或无效时返回 {255, 255}。
[[nodiscard]] OcrRoiDiffMetrics compare_ocr_roi_fingerprints(const OcrRoiFingerprint& a,
                                                             const OcrRoiFingerprint& b) noexcept;

// 查询跨帧 OCR 指纹缓存环境开关（默认开启；设置 PETIT_OCR_CACHE=0/off/false/disable 时关闭）。
[[nodiscard]] bool is_ocr_cross_frame_cache_enabled_by_env() noexcept;

// 查询紧致单行 only_rec=true 快速路径环境开关（默认开启；设置 PETIT_OCR_ONLY_REC=0/off/false/disable 时强制退回 det+rec）。
[[nodiscard]] bool is_ocr_only_rec_enabled_by_env() noexcept;

// 返回指纹 16x16 网格中的最大局部明暗跨度（0..255）；用于 only_rec 零额外遍历过滤纯色/空白 ROI 防 CTC 幻觉。
[[nodiscard]] std::uint8_t ocr_roi_fingerprint_max_span(const OcrRoiFingerprint& fp) noexcept;

// 线程安全、有界 LRU 的跨帧 OCR ROI 像素指纹短路缓存：
// 严格要求 (region, frame_w, frame_h) 坐标与尺寸完全一致（避免命中后点击框偏移）、未超过 TTL 且指纹差异过线。
class OcrRoiFingerprintCache {
public:
    explicit OcrRoiFingerprintCache(OcrRoiCacheConfig cfg = {});

    // 查询跨帧缓存：命中时将上次识别结果拷贝到 out_hits、刷新 LRU 热度并返回 true；
    // 未命中或超时返回 false（自动失效过期槽位）。
    [[nodiscard]] bool lookup(const Rect& clamped_roi,
                              int frame_w,
                              int frame_h,
                              const OcrRoiFingerprint& fp,
                              double now_s,
                              std::vector<OcrHit>& out_hits,
                              const OcrOptions& options = {});

    // 写入一次已确认成功的 OCR 识别结果（允许合法空列表以短路静态无弹窗帧；调用失败严禁写入）。
    void store(const Rect& clamped_roi,
               int frame_w,
               int frame_h,
               const OcrRoiFingerprint& fp,
               std::vector<OcrHit> hits,
               double now_s,
               const OcrOptions& options = {});

    void clear() noexcept;
    [[nodiscard]] OcrRoiCacheStats stats() const noexcept;
    [[nodiscard]] std::size_t active_slot_count() const noexcept;
    [[nodiscard]] const OcrRoiCacheConfig& config() const noexcept { return cfg_; }

private:
    struct Slot {
        bool valid = false;
        Rect region{};
        int frame_w = 0;
        int frame_h = 0;
        bool only_rec = false;
        std::string model;
        OcrRoiFingerprint fingerprint{};
        std::vector<OcrHit> hits;
        double stored_at_s = 0.0;
        std::uint64_t last_access_seq = 0;
    };

    OcrRoiCacheConfig cfg_{};
    mutable std::mutex mu_;
    std::vector<Slot> slots_;
    std::uint64_t access_seq_ = 0;
    OcrRoiCacheStats stats_{};
};

} // namespace petit::perception
