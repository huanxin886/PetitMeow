#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <deque>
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
                                                          int tolerance_px = 0) {
        auto view_res = get_ocr_roi_view(ocr, roi, tolerance_px);
        if (!view_res.ok()) {
            return Result<std::vector<OcrHit>>::failure(view_res.code, std::move(view_res.error));
        }
        return Result<std::vector<OcrHit>>::success(
            std::vector<OcrHit>(view_res.value.begin(), view_res.value.end()));
    }

    template <OcrProviderLike OcrProvider>
    [[nodiscard]] Result<std::vector<OcrHit>> get_ocr_roi(OcrProvider* ocr,
                                                          const Rect& roi,
                                                          int tolerance_px = 0) {
        if (ocr == nullptr) {
            return Result<std::vector<OcrHit>>::failure(
                ErrorCode::EnvRuntimeUnavailable,
                "frame_perception: ocr provider is null");
        }
        return get_ocr_roi(*ocr, roi, tolerance_px);
    }

    template <OcrProviderLike OcrProvider>
    [[nodiscard]] Result<std::span<const OcrHit>> get_ocr_roi_view(OcrProvider& ocr,
                                                                   const Rect& roi,
                                                                   int tolerance_px = 0) {
        const auto clamped_res = prepare_ocr_roi(roi);
        if (!clamped_res.ok()) {
            return Result<std::span<const OcrHit>>::failure(clamped_res.code, clamped_res.error);
        }
        const Rect clamped = clamped_res.value;
        if (const auto* cached = lookup_ocr_roi_cache(clamped, tolerance_px); cached != nullptr) {
            ++stats_.ocr_cache_hits;
            return Result<std::span<const OcrHit>>::success(
                std::span<const OcrHit>(cached->data(), cached->size()));
        }
        ++stats_.ocr_cache_misses;
        std::vector<OcrHit> hits = ocr.recognize(frame_, clamped);
        const auto& stored = store_ocr_roi_cache(clamped, std::move(hits));
        return Result<std::span<const OcrHit>>::success(
            std::span<const OcrHit>(stored.data(), stored.size()));
    }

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
        std::vector<OcrHit> hits;
    };

    static constexpr std::size_t kMaxResizePoolSlots = 8;
    static constexpr std::size_t kMaxOcrPoolSlots = 32;

    void clear_frame_slots() noexcept;
    [[nodiscard]] Result<Rect> prepare_ocr_roi(const Rect& roi) const;
    [[nodiscard]] const std::vector<OcrHit>* lookup_ocr_roi_cache(const Rect& clamped_roi,
                                                                  int tolerance_px) const noexcept;
    [[nodiscard]] const std::vector<OcrHit>& store_ocr_roi_cache(const Rect& clamped_roi,
                                                                 std::vector<OcrHit> hits);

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

    std::optional<DialoguePerception> dialogue_slot_;
    std::optional<OverlayPerception> overlay_slot_;
    std::optional<HudPerception> hud_slot_;
    std::optional<ToolPerception> tool_slot_;
    std::optional<FoodPerception> food_slot_;
};

} // namespace petit::perception
