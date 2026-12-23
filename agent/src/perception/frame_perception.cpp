#include "petit/perception/frame_perception.hpp"

#include <algorithm>
#include <limits>

#include "petit/common/vision/resize_area.hpp"

namespace petit::perception {

namespace {

bool same_image_layout(const ImageView& frame,
                       const std::uint8_t* ptr,
                       int w,
                       int h,
                       int ch,
                       int stride) noexcept {
    return frame.data() == ptr &&
           frame.width() == w &&
           frame.height() == h &&
           frame.channels() == ch &&
           frame.stride() == stride;
}

bool checked_image_bytes(int w, int h, int ch, std::size_t& out_bytes) noexcept {
    if (w <= 0 || h <= 0 || ch <= 0) {
        return false;
    }
    if (w > std::numeric_limits<int>::max() / ch) {
        return false;
    }
    const auto uw = static_cast<std::size_t>(w);
    const auto uh = static_cast<std::size_t>(h);
    const auto uc = static_cast<std::size_t>(ch);
    constexpr std::size_t kMaxSize = std::numeric_limits<std::size_t>::max();
    if (uw > kMaxSize / uh) {
        return false;
    }
    const std::size_t pixels = uw * uh;
    if (pixels > kMaxSize / uc) {
        return false;
    }
    out_bytes = pixels * uc;
    return true;
}

std::uint64_t synthesize_stamp_id(const FrameStamp& stamp) noexcept {
    if (!stamp.is_known() || stamp.frame_seq < 0) {
        return 0u;
    }
    const auto gen = static_cast<std::uint64_t>(stamp.generation >= 0 ? stamp.generation : 0);
    const auto seq = static_cast<std::uint64_t>(stamp.frame_seq);
    const std::uint64_t mixed = (gen * 0x9E3779B97F4A7C15ULL) ^ (seq + 1ULL);
    return (mixed != 0u) ? mixed : 1u;
}

int abs_diff_int(int a, int b) noexcept {
    const std::int64_t d = static_cast<std::int64_t>(a) - static_cast<std::int64_t>(b);
    const std::int64_t ad = (d < 0) ? -d : d;
    if (ad > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
        return std::numeric_limits<int>::max();
    }
    return static_cast<int>(ad);
}

} // namespace

bool FramePerception::reset_for_frame(const ImageView& frame, std::uint64_t frame_id) {
    if (frame.empty()) {
        const bool was_bound = bound_;
        invalidate();
        frame_ = ImageView{};
        identity_ = FrameIdentity{};
        bound_ = false;
        if (was_bound) {
            ++stats_.frame_resets;
        }
        return was_bound;
    }

    if (bound_ &&
        !identity_.has_stamp &&
        frame_id != 0u &&
        identity_.frame_id == frame_id &&
        same_image_layout(frame,
                          identity_.data_ptr,
                          identity_.width,
                          identity_.height,
                          identity_.channels,
                          identity_.stride)) {
        return false;
    }

    clear_frame_slots();
    frame_ = frame;
    identity_.frame_id = frame_id;
    identity_.data_ptr = frame.data();
    identity_.width = frame.width();
    identity_.height = frame.height();
    identity_.channels = frame.channels();
    identity_.stride = frame.stride();
    identity_.has_stamp = false;
    identity_.stamp = FrameStamp::unknown();
    bound_ = true;
    ++stats_.frame_resets;
    return true;
}

bool FramePerception::reset_for_frame(const ImageView& frame, const FrameStamp& stamp) {
    if (frame.empty()) {
        const bool was_bound = bound_;
        invalidate();
        frame_ = ImageView{};
        identity_ = FrameIdentity{};
        bound_ = false;
        if (was_bound) {
            ++stats_.frame_resets;
        }
        return was_bound;
    }

    const bool stamp_identifiable = stamp.is_known() && stamp.frame_seq >= 0;
    if (bound_ &&
        identity_.has_stamp &&
        stamp_identifiable &&
        identity_.stamp.protocol_version == stamp.protocol_version &&
        identity_.stamp.generation == stamp.generation &&
        identity_.stamp.frame_seq == stamp.frame_seq &&
        identity_.stamp.monotonic_ns == stamp.monotonic_ns &&
        identity_.stamp.blank_seeded == stamp.blank_seeded &&
        same_image_layout(frame,
                          identity_.data_ptr,
                          identity_.width,
                          identity_.height,
                          identity_.channels,
                          identity_.stride)) {
        return false;
    }

    clear_frame_slots();
    frame_ = frame;
    identity_.frame_id = synthesize_stamp_id(stamp);
    identity_.data_ptr = frame.data();
    identity_.width = frame.width();
    identity_.height = frame.height();
    identity_.channels = frame.channels();
    identity_.stride = frame.stride();
    identity_.has_stamp = stamp_identifiable;
    identity_.stamp = stamp;
    bound_ = true;
    ++stats_.frame_resets;
    return true;
}

void FramePerception::clear_frame_slots() noexcept {
    // 仅重置逻辑有效标志，保留 resize_slots_ 与有限数量 ocr_slots_ 的堆缓冲供下帧零分配复用；
    // 换帧时当帧无存活视图，超出软上限的 OCR 尾槽按需收缩以防跨帧内存常驻增长。
    for (auto& slot : resize_slots_) {
        slot.valid_for_frame = false;
    }
    active_ocr_count_ = 0;
    while (ocr_slots_.size() > kMaxOcrPoolSlots) {
        ocr_slots_.pop_back();
    }
    dialogue_slot_.reset();
    overlay_slot_.reset();
    hud_slot_.reset();
    tool_slot_.reset();
    food_slot_.reset();
}

void FramePerception::invalidate() noexcept {
    clear_frame_slots();
}

void FramePerception::detach_frame() noexcept {
    clear_frame_slots();
    frame_ = ImageView{};
    identity_ = FrameIdentity{};
    bound_ = false;
}

void FramePerception::release_buffers() noexcept {
    clear_frame_slots();
    resize_slots_.clear();
    ocr_slots_.clear();
    frame_ = ImageView{};
    identity_ = FrameIdentity{};
    bound_ = false;
}

std::size_t FramePerception::active_resize_count() const noexcept {
    std::size_t count = 0;
    for (const auto& slot : resize_slots_) {
        if (slot.valid_for_frame) {
            ++count;
        }
    }
    return count;
}

Result<ImageView> FramePerception::get_resized_area(int dst_w, int dst_h) {
    if (!has_frame()) {
        return Result<ImageView>::failure(
            ErrorCode::PerceptionEmptyFrame,
            "frame_perception: no valid frame bound for resize");
    }
    if (dst_w <= 0 || dst_h <= 0) {
        return Result<ImageView>::failure(
            ErrorCode::TaskInvalidConfig,
            "frame_perception: resize target dimensions must be positive");
    }

    const int channels = frame_.channels();
    if (dst_w == frame_.width() && dst_h == frame_.height()) {
        ++stats_.resize_cache_hits;
        return Result<ImageView>::success(frame_);
    }

    std::size_t need_bytes = 0;
    if (!checked_image_bytes(dst_w, dst_h, channels, need_bytes)) {
        return Result<ImageView>::failure(
            ErrorCode::TaskInvalidConfig,
            "frame_perception: resize target buffer size overflow");
    }

    // 1. 优先查当前帧已计算的同尺寸缓存槽位（零拷贝命中）。
    for (const auto& slot : resize_slots_) {
        if (slot.valid_for_frame &&
            slot.width == dst_w &&
            slot.height == dst_h &&
            slot.channels == channels) {
            ++stats_.resize_cache_hits;
            return Result<ImageView>::success(
                ImageView(slot.buffer.data(), dst_w, dst_h, channels, dst_w * channels));
        }
    }

    // 2. 缓存未命中：优先复用上一帧相同 (dst_w, dst_h, channels) 的空闲缓冲，实现零堆分配与稳定指针复用。
    ++stats_.resize_cache_misses;
    ResizeSlot* target = nullptr;
    for (auto& slot : resize_slots_) {
        if (!slot.valid_for_frame &&
            slot.width == dst_w &&
            slot.height == dst_h &&
            slot.channels == channels) {
            target = &slot;
            break;
        }
    }
    // 若无同尺寸空闲槽位且池已达软上限，则复用任一空闲槽位避免缓冲池无限增长。
    if (target == nullptr && resize_slots_.size() >= kMaxResizePoolSlots) {
        for (auto& slot : resize_slots_) {
            if (!slot.valid_for_frame) {
                target = &slot;
                break;
            }
        }
    }
    if (target == nullptr) {
        resize_slots_.emplace_back();
        target = &resize_slots_.back();
    } else if (target->buffer.capacity() >= need_bytes) {
        ++stats_.resize_buffer_reuses;
    }

    if (target->buffer.size() != need_bytes) {
        target->buffer.resize(need_bytes);
    }

    const int dst_stride = dst_w * channels;
    const bool ok = common::resize_area_u8(frame_.data(),
                                           frame_.width(),
                                           frame_.height(),
                                           frame_.stride(),
                                           channels,
                                           target->buffer.data(),
                                           dst_w,
                                           dst_h,
                                           dst_stride);
    if (!ok) {
        target->valid_for_frame = false;
        return Result<ImageView>::failure(
            ErrorCode::TaskInternalError,
            "frame_perception: resize_area_u8 execution failed");
    }

    target->width = dst_w;
    target->height = dst_h;
    target->channels = channels;
    target->valid_for_frame = true;
    return Result<ImageView>::success(
        ImageView(target->buffer.data(), dst_w, dst_h, channels, dst_stride));
}

Result<Rect> FramePerception::prepare_ocr_roi(const Rect& roi) const {
    if (!has_frame()) {
        return Result<Rect>::failure(
            ErrorCode::PerceptionEmptyFrame,
            "frame_perception: no valid frame bound for ocr");
    }
    if (roi.empty()) {
        return Result<Rect>::failure(
            ErrorCode::PerceptionOcrFailed,
            "frame_perception: ocr roi is empty");
    }
    const Rect clamped = roi.clamped(frame_.width(), frame_.height());
    if (clamped.empty()) {
        return Result<Rect>::failure(
            ErrorCode::PerceptionOcrFailed,
            "frame_perception: ocr roi is out of frame bounds");
    }
    return Result<Rect>::success(clamped);
}

const std::vector<OcrHit>* FramePerception::lookup_ocr_roi_cache(const Rect& clamped_roi,
                                                                 int tolerance_px) const noexcept {
    // 精确匹配最优先。
    for (std::size_t i = 0; i < active_ocr_count_; ++i) {
        if (ocr_slots_[i].roi == clamped_roi) {
            return &ocr_slots_[i].hits;
        }
    }
    if (tolerance_px <= 0) {
        return nullptr;
    }

    // 显式启用近邻容差时，仅在四条边均位于 tolerance_px 内时命中，取总边误差最小项。
    const std::vector<OcrHit>* best = nullptr;
    std::int64_t best_dist = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < active_ocr_count_; ++i) {
        const Rect& r = ocr_slots_[i].roi;
        const int dx0 = abs_diff_int(r.x, clamped_roi.x);
        const int dy0 = abs_diff_int(r.y, clamped_roi.y);
        const int dx1 = abs_diff_int(r.right(), clamped_roi.right());
        const int dy1 = abs_diff_int(r.bottom(), clamped_roi.bottom());
        if (dx0 <= tolerance_px && dy0 <= tolerance_px &&
            dx1 <= tolerance_px && dy1 <= tolerance_px) {
            const std::int64_t dist =
                static_cast<std::int64_t>(dx0) + dy0 + dx1 + dy1;
            if (dist < best_dist) {
                best_dist = dist;
                best = &ocr_slots_[i].hits;
            }
        }
    }
    return best;
}

const std::vector<OcrHit>& FramePerception::store_ocr_roi_cache(const Rect& clamped_roi,
                                                                std::vector<OcrHit> hits) {
    if (active_ocr_count_ < ocr_slots_.size()) {
        OcrSlot& slot = ocr_slots_[active_ocr_count_++];
        slot.roi = clamped_roi;
        slot.hits = std::move(hits);
        return slot.hits;
    }
    ocr_slots_.push_back(OcrSlot{clamped_roi, std::move(hits)});
    active_ocr_count_ = ocr_slots_.size();
    return ocr_slots_.back().hits;
}

} // namespace petit::perception
