#include "petit/perception/frame_perception.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/resize_area.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"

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
    food_bag_open_slot_.reset();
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
                                                                 int tolerance_px,
                                                                 const OcrOptions& options) const noexcept {
    // 精确匹配最优先（同时严格校验 only_rec 与 model，杜绝同 ROI 不同识别模式串读）。
    for (std::size_t i = 0; i < active_ocr_count_; ++i) {
        if (ocr_slots_[i].roi == clamped_roi &&
            ocr_slots_[i].only_rec == options.only_rec &&
            ocr_slots_[i].model == options.model) {
            return &ocr_slots_[i].hits;
        }
    }
    if (tolerance_px <= 0) {
        return nullptr;
    }

    // 显式启用近邻容差时，仅在四条边均位于 tolerance_px 内且模式一致时命中，取总边误差最小项。
    const std::vector<OcrHit>* best = nullptr;
    std::int64_t best_dist = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < active_ocr_count_; ++i) {
        if (ocr_slots_[i].only_rec != options.only_rec || ocr_slots_[i].model != options.model) {
            continue;
        }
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
                                                                std::vector<OcrHit> hits,
                                                                const OcrOptions& options) {
    // 若同帧内已存在完全相同的 (clamped_roi, only_rec, model)，原地更新以防重复追加同键槽位。
    for (std::size_t i = 0; i < active_ocr_count_; ++i) {
        if (ocr_slots_[i].roi == clamped_roi &&
            ocr_slots_[i].only_rec == options.only_rec &&
            ocr_slots_[i].model == options.model) {
            ocr_slots_[i].hits = std::move(hits);
            return ocr_slots_[i].hits;
        }
    }
    if (active_ocr_count_ < ocr_slots_.size()) {
        OcrSlot& slot = ocr_slots_[active_ocr_count_++];
        slot.roi = clamped_roi;
        slot.only_rec = options.only_rec;
        slot.model.assign(options.model.data(), options.model.size());
        slot.hits = std::move(hits);
        return slot.hits;
    }
    OcrSlot created{};
    created.roi = clamped_roi;
    created.only_rec = options.only_rec;
    created.model.assign(options.model.data(), options.model.size());
    created.hits = std::move(hits);
    ocr_slots_.push_back(std::move(created));
    active_ocr_count_ = ocr_slots_.size();
    return ocr_slots_.back().hits;
}

const std::vector<OcrHit>* FramePerception::try_hit_ocr_roi_cache(const Rect& roi,
                                                                  int tolerance_px,
                                                                  const OcrOptions& options) noexcept {
    if (in_ocr_fetch_ || !has_frame() || roi.empty()) {
        return nullptr;
    }
    const Rect clamped = roi.clamped(frame_.width(), frame_.height());
    if (clamped.empty()) {
        return nullptr;
    }
    const auto* cached = lookup_ocr_roi_cache(clamped, tolerance_px, options);
    if (cached != nullptr) {
        ++stats_.ocr_cache_hits;
    }
    return cached;
}

void FramePerception::record_external_ocr_roi_result(const Rect& roi,
                                                     std::vector<OcrHit> hits,
                                                     const OcrOptions& options) {
    if (in_ocr_fetch_ || !has_frame() || roi.empty()) {
        return;
    }
    const Rect clamped = roi.clamped(frame_.width(), frame_.height());
    if (clamped.empty()) {
        return;
    }
    ++stats_.ocr_cache_misses;
    (void)store_ocr_roi_cache(clamped, std::move(hits), options);
}

bool FramePerception::get_or_compute_food_bag_open(const ImageView& frame,
                                                   const FoodVision& fv) {
    if (food_bag_open_slot_.has_value()) {
        ++stats_.slot_cache_hits;
        return *food_bag_open_slot_;
    }
    ++stats_.slot_cache_misses;
    if (frame.empty()) {
        food_bag_open_slot_ = false;
        return false;
    }
    const CoordMapper mapper(frame.width(), frame.height());
    const bool open = fv.detect_food_bag_open(frame, mapper).is_any_bag_open();
    food_bag_open_slot_ = open;
    return open;
}

bool FramePerception::get_or_compute_food_bag_open(const ImageView& frame,
                                                   const FoodVision& fv,
                                                   const CoordMapper& mapper) {
    if (food_bag_open_slot_.has_value()) {
        ++stats_.slot_cache_hits;
        return *food_bag_open_slot_;
    }
    ++stats_.slot_cache_misses;
    const bool open = frame.empty() ? false : fv.detect_food_bag_open(frame, mapper).is_any_bag_open();
    food_bag_open_slot_ = open;
    return open;
}

OcrRoiFingerprint compute_ocr_roi_fingerprint(const ImageView& frame,
                                              const Rect& clamped_roi) noexcept {
    OcrRoiFingerprint fp{};
    if (frame.empty() || clamped_roi.empty()) {
        return fp;
    }
    const int ch = frame.channels();
    if (ch != 1 && ch != 3 && ch != 4) {
        return fp;
    }
    if (clamped_roi.x < 0 || clamped_roi.y < 0 ||
        clamped_roi.x > frame.width() - clamped_roi.w ||
        clamped_roi.y > frame.height() - clamped_roi.h) {
        return fp;
    }

    const int rw = clamped_roi.w;
    const int rh = clamped_roi.h;
    const int base_x = clamped_roi.x;
    const int base_y = clamped_roi.y;

    for (int by = 0; by < OcrRoiFingerprint::kGridH; ++by) {
        const int y0 = (by * rh) / OcrRoiFingerprint::kGridH;
        int y1 = ((by + 1) * rh) / OcrRoiFingerprint::kGridH;
        if (y1 <= y0) {
            y1 = std::min(rh, y0 + 1);
        }
        // 采样步长封顶 <=4px：面板/按钮 ROI 接近全像素覆盖，即便全屏 1280x720 也不会让 >=5px 字符/角标掉进采样缝隙。
        const int step_y = std::clamp((y1 - y0) / 8, 1, 4);

        for (int bx = 0; bx < OcrRoiFingerprint::kGridW; ++bx) {
            const int x0 = (bx * rw) / OcrRoiFingerprint::kGridW;
            int x1 = ((bx + 1) * rw) / OcrRoiFingerprint::kGridW;
            if (x1 <= x0) {
                x1 = std::min(rw, x0 + 1);
            }
            const int step_x = std::clamp((x1 - x0) / 8, 1, 4);

            std::uint64_t luma_sum = 0;
            std::uint32_t sample_cnt = 0;
            std::uint32_t min_luma = 255u;
            std::uint32_t max_luma = 0u;
            for (int y = y0; y < y1; y += step_y) {
                const std::uint8_t* row = frame.row(base_y + y);
                if (ch == 1) {
                    for (int x = x0; x < x1; x += step_x) {
                        const std::uint32_t lv = row[base_x + x];
                        luma_sum += lv;
                        if (lv < min_luma) min_luma = lv;
                        if (lv > max_luma) max_luma = lv;
                        ++sample_cnt;
                    }
                } else {
                    for (int x = x0; x < x1; x += step_x) {
                        const std::uint8_t* p =
                            row + static_cast<std::size_t>(base_x + x) * static_cast<std::size_t>(ch);
                        // 快速整数亮度近似（0.25B + 0.5G + 0.25R），零浮点转换。
                        const std::uint32_t lv = (static_cast<std::uint32_t>(p[0]) +
                                                  (static_cast<std::uint32_t>(p[1]) << 1u) +
                                                  static_cast<std::uint32_t>(p[2])) >> 2u;
                        luma_sum += lv;
                        if (lv < min_luma) min_luma = lv;
                        if (lv > max_luma) max_luma = lv;
                        ++sample_cnt;
                    }
                }
            }
            const std::size_t cell_idx =
                static_cast<std::size_t>(by * OcrRoiFingerprint::kGridW + bx);
            const std::uint64_t q4 = (sample_cnt > 0u)
                                         ? (((luma_sum << 4u) + (sample_cnt >> 1u)) / sample_cnt)
                                         : 0u;
            fp.cells_q4[cell_idx] = static_cast<std::uint16_t>(std::min<std::uint64_t>(q4, 4080u));
            fp.cell_span_u8[cell_idx] =
                (sample_cnt > 0u) ? static_cast<std::uint8_t>(max_luma - min_luma) : 0u;
        }
    }

    fp.width = rw;
    fp.height = rh;
    fp.valid = true;
    return fp;
}

OcrRoiDiffMetrics compare_ocr_roi_fingerprints(const OcrRoiFingerprint& a,
                                               const OcrRoiFingerprint& b) noexcept {
    if (!a.valid || !b.valid || a.width != b.width || a.height != b.height) {
        return OcrRoiDiffMetrics{255.0, 255.0, 255.0};
    }
    std::uint32_t sum_diff_q4 = 0;
    std::uint32_t max_diff_q4 = 0;
    std::uint32_t max_span_diff = 0;
    for (std::size_t i = 0; i < OcrRoiFingerprint::kCellCount; ++i) {
        const std::uint16_t va = a.cells_q4[i];
        const std::uint16_t vb = b.cells_q4[i];
        const std::uint32_t d = (va >= vb) ? static_cast<std::uint32_t>(va - vb)
                                           : static_cast<std::uint32_t>(vb - va);
        sum_diff_q4 += d;
        if (d > max_diff_q4) {
            max_diff_q4 = d;
        }
        const std::uint8_t sa = a.cell_span_u8[i];
        const std::uint8_t sb = b.cell_span_u8[i];
        const std::uint32_t sd = (sa >= sb) ? static_cast<std::uint32_t>(sa - sb)
                                            : static_cast<std::uint32_t>(sb - sa);
        if (sd > max_span_diff) {
            max_span_diff = sd;
        }
    }
    return OcrRoiDiffMetrics{
        static_cast<double>(sum_diff_q4) / (16.0 * static_cast<double>(OcrRoiFingerprint::kCellCount)),
        static_cast<double>(max_diff_q4) / 16.0,
        static_cast<double>(max_span_diff),
    };
}

bool is_ocr_cross_frame_cache_enabled_by_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_OCR_CACHE");
    if (!raw.has_value() || raw->empty()) {
        return true;
    }
    const std::string low = common::to_lower_ascii(common::trim_ascii_view(*raw));
    if (low == "0" || low == "off" || low == "false" || low == "disable" || low == "disabled") {
        return false;
    }
    return true;
}

bool is_ocr_only_rec_enabled_by_env() noexcept {
    const auto raw = common::get_runtime_env("PETIT_OCR_ONLY_REC");
    if (!raw.has_value() || raw->empty()) {
        return true;
    }
    const std::string low = common::to_lower_ascii(common::trim_ascii_view(*raw));
    if (low == "0" || low == "off" || low == "false" || low == "disable" || low == "disabled") {
        return false;
    }
    return true;
}

std::uint8_t ocr_roi_fingerprint_max_span(const OcrRoiFingerprint& fp) noexcept {
    if (!fp.valid) {
        return 0u;
    }
    std::uint8_t max_span = 0u;
    for (std::uint8_t s : fp.cell_span_u8) {
        if (s > max_span) {
            max_span = s;
        }
    }
    return max_span;
}

OcrRoiFingerprintCache::OcrRoiFingerprintCache(OcrRoiCacheConfig cfg)
    : cfg_(cfg), slots_(cfg.max_slots) {
    if (!std::isfinite(cfg_.ttl_s) || cfg_.ttl_s < 0.0) {
        cfg_.ttl_s = 2.5;
    }
    if (!std::isfinite(cfg_.max_mad) || cfg_.max_mad < 0.0) {
        cfg_.max_mad = 1.2;
    }
    if (!std::isfinite(cfg_.max_cell_diff) || cfg_.max_cell_diff < 0.0) {
        cfg_.max_cell_diff = 6.0;
    }
    if (!std::isfinite(cfg_.max_span_diff) || cfg_.max_span_diff < 0.0) {
        cfg_.max_span_diff = 18.0;
    }
}

bool OcrRoiFingerprintCache::lookup(const Rect& clamped_roi,
                                    int frame_w,
                                    int frame_h,
                                    const OcrRoiFingerprint& fp,
                                    double now_s,
                                    std::vector<OcrHit>& out_hits,
                                    const OcrOptions& options) {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.lookups;
    if (slots_.empty() || !fp.valid || clamped_roi.empty() || frame_w <= 0 || frame_h <= 0 ||
        !std::isfinite(now_s)) {
        ++stats_.misses;
        return false;
    }

    for (auto& slot : slots_) {
        if (!slot.valid ||
            slot.region != clamped_roi ||
            slot.frame_w != frame_w ||
            slot.frame_h != frame_h ||
            slot.only_rec != options.only_rec ||
            slot.model != options.model) {
            continue;
        }
        // 时钟回拨或超过 TTL 一律失效，避免跨场景残留过期 OCR 文本。
        const double age_s = now_s - slot.stored_at_s;
        if (age_s < 0.0 || age_s > cfg_.ttl_s) {
            slot.valid = false;
            slot.hits.clear();
            ++stats_.ttl_expirations;
            continue;
        }
        const OcrRoiDiffMetrics diff = compare_ocr_roi_fingerprints(slot.fingerprint, fp);
        if (diff.mad <= cfg_.max_mad &&
            diff.max_cell_diff <= cfg_.max_cell_diff &&
            diff.max_span_diff <= cfg_.max_span_diff) {
            slot.last_access_seq = ++access_seq_;
            ++stats_.hits;
            out_hits = slot.hits;
            return true;
        }
    }

    ++stats_.misses;
    return false;
}

void OcrRoiFingerprintCache::store(const Rect& clamped_roi,
                                   int frame_w,
                                   int frame_h,
                                   const OcrRoiFingerprint& fp,
                                   std::vector<OcrHit> hits,
                                   double now_s,
                                   const OcrOptions& options) {
    std::lock_guard<std::mutex> lock(mu_);
    if (slots_.empty() || !fp.valid || clamped_roi.empty() || frame_w <= 0 || frame_h <= 0 ||
        !std::isfinite(now_s)) {
        return;
    }

    Slot* target = nullptr;
    // 1. 优先覆盖相同 (region, frame_w, frame_h, only_rec, model) 的既有槽位，避免同 ROI 画面变化后产生多份脏槽。
    for (auto& slot : slots_) {
        if (slot.valid &&
            slot.region == clamped_roi &&
            slot.frame_w == frame_w &&
            slot.frame_h == frame_h &&
            slot.only_rec == options.only_rec &&
            slot.model == options.model) {
            target = &slot;
            break;
        }
    }
    // 2. 其次复用空闲槽或已过期槽。
    if (target == nullptr) {
        for (auto& slot : slots_) {
            if (!slot.valid) {
                target = &slot;
                break;
            }
            const double age_s = now_s - slot.stored_at_s;
            if (age_s < 0.0 || age_s > cfg_.ttl_s) {
                slot.valid = false;
                slot.hits.clear();
                ++stats_.ttl_expirations;
                target = &slot;
                break;
            }
        }
    }
    // 3. 槽满时淘汰最久未访问槽（真 LRU）。
    if (target == nullptr) {
        target = &slots_[0];
        for (auto& slot : slots_) {
            if (slot.last_access_seq < target->last_access_seq) {
                target = &slot;
            }
        }
        ++stats_.evictions;
    }

    target->valid = true;
    target->region = clamped_roi;
    target->frame_w = frame_w;
    target->frame_h = frame_h;
    target->only_rec = options.only_rec;
    target->model.assign(options.model.data(), options.model.size());
    target->fingerprint = fp;
    target->hits = std::move(hits);
    target->stored_at_s = now_s;
    target->last_access_seq = ++access_seq_;
}

void OcrRoiFingerprintCache::clear() noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& slot : slots_) {
        slot.valid = false;
        slot.only_rec = false;
        slot.model.clear();
        slot.hits.clear();
        slot.last_access_seq = 0;
    }
    access_seq_ = 0;
}

OcrRoiCacheStats OcrRoiFingerprintCache::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

std::size_t OcrRoiFingerprintCache::active_slot_count() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    std::size_t count = 0;
    for (const auto& slot : slots_) {
        if (slot.valid) {
            ++count;
        }
    }
    return count;
}

} // namespace petit::perception
