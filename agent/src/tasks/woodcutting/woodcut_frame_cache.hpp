#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"

namespace petit::nav {

// 计算整帧像素内容的标准 IEEE 802.3 CRC32（按行忽略 stride 尾填充，与 zlib.crc32(ascontiguousarray) 等价）。
[[nodiscard]] inline std::uint32_t compute_frame_crc32(const ImageView& frame) noexcept {
    static const std::array<std::uint32_t, 256> kTable = [] {
        std::array<std::uint32_t, 256> tbl{};
        for (std::uint32_t i = 0; i < 256u; ++i) {
            std::uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            tbl[i] = c;
        }
        return tbl;
    }();

    if (frame.empty()) return 0u;
    const std::size_t row_bytes =
        static_cast<std::size_t>(frame.width()) * static_cast<std::size_t>(frame.channels());
    std::uint32_t crc = 0xFFFFFFFFu;
    for (int y = 0; y < frame.height(); ++y) {
        const std::uint8_t* row = frame.row(y);
        for (std::size_t x = 0; x < row_bytes; ++x) {
            crc = kTable[(crc ^ row[x]) & 0xFFu] ^ (crc >> 8);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

// 统一 FIFO 帧内容哈希缓存（对齐上游 #1584 FrameCache）：
// - 键为 (width, height, channels, full_frame_crc32, context)，兼容复用抓帧缓冲区覆写；
// - 命中不提升队首，严格按插入顺序 FIFO 淘汰超出 capacity 的旧条目；
// - 返回 std::shared_ptr<const T> 保证缓存掩膜只读不可被单个消费方篡改；
// - clear() 替换底层 Storage 实例，确保计算中途触发 clear() 时过时结果绝不写回新缓存。
template <typename T, typename ContextKey>
class WoodcutFrameCache {
public:
    explicit WoodcutFrameCache(std::size_t capacity = 4)
        : capacity_(capacity > 0 ? capacity : 1),
          storage_(std::make_shared<Storage>()) {}

    void clear() {
        storage_ = std::make_shared<Storage>();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return storage_->entries.size();
    }

    template <typename ComputeFn>
    std::shared_ptr<const T> get_or_compute(const ImageView& frame,
                                            const ContextKey& context,
                                            ComputeFn&& compute,
                                            bool* out_cache_hit = nullptr) {
        if (frame.empty()) {
            if (out_cache_hit != nullptr) *out_cache_hit = false;
            return compute();
        }
        auto local_storage = storage_;
        const Key key{
            frame.width(),
            frame.height(),
            frame.channels(),
            compute_frame_crc32(frame),
            context,
        };
        for (const auto& entry : local_storage->entries) {
            if (entry.first == key) {
                if (out_cache_hit != nullptr) *out_cache_hit = true;
                return entry.second;
            }
        }
        if (out_cache_hit != nullptr) *out_cache_hit = false;
        std::shared_ptr<const T> value = compute();
        if (value != nullptr) {
            local_storage->entries.emplace(local_storage->entries.begin(), key, value);
            if (local_storage->entries.size() > capacity_) {
                local_storage->entries.resize(capacity_);
            }
        }
        return value;
    }

private:
    struct Key {
        int width = 0;
        int height = 0;
        int channels = 0;
        std::uint32_t crc32 = 0;
        ContextKey context{};

        bool operator==(const Key&) const = default;
    };

    struct Storage {
        std::vector<std::pair<Key, std::shared_ptr<const T>>> entries;
    };

    std::size_t capacity_ = 4;
    std::shared_ptr<Storage> storage_;
};

struct WoodcutLineSceneCacheStats {
    std::uint64_t line_hits = 0;
    std::uint64_t line_misses = 0;
    std::uint64_t tile_hits = 0;
    std::uint64_t tile_misses = 0;
    std::uint64_t clears = 0;
};

// 白线砍树两层只读帧场景缓存（对齐上游 #1584 + #777）：
// - 第一层按 (out_w, out_h, line_tag) 缓存白线分割结果，使同帧 line_only -> full 升级与起步四向探测共享白线分割；
// - 第二层按 (out_w, out_h, line_tag, tile_tag, 阈值) 缓存砍树点分割结果，仅在 include_tiles 时按需推理；
// - 切换任意分割器（含切换后再还原回原指针）均立即清空两层缓存，杜绝复用旧分割器结果。
class WoodcutLineSceneCache {
public:
    explicit WoodcutLineSceneCache(std::size_t capacity = 4)
        : line_cache_(capacity), tile_cache_(capacity) {}

    void set_line_segmenter_tag(std::uintptr_t tag) {
        line_tag_ = tag;
        clear();
    }

    void set_tile_segmenter_tag(std::uintptr_t tag) {
        tile_tag_ = tag;
        clear();
    }

    void clear() {
        line_cache_.clear();
        tile_cache_.clear();
        ++stats_.clears;
    }

    [[nodiscard]] const WoodcutLineSceneCacheStats& stats() const noexcept {
        return stats_;
    }

    template <typename ComputeFn>
    std::shared_ptr<const InlandSegResult> get_or_compute_line(const ImageView& frame,
                                                               int out_w,
                                                               int out_h,
                                                               ComputeFn&& compute) {
        const LineContext ctx{out_w, out_h, line_tag_};
        bool hit = false;
        auto res = line_cache_.get_or_compute(frame, ctx, std::forward<ComputeFn>(compute), &hit);
        if (hit) ++stats_.line_hits;
        else ++stats_.line_misses;
        return res;
    }

    template <typename ComputeFn>
    std::shared_ptr<const ChopTileSegResult> get_or_compute_tile(const ImageView& frame,
                                                                 int out_w,
                                                                 int out_h,
                                                                 double tile_thr,
                                                                 double grow_thr,
                                                                 double soil_thr,
                                                                 ComputeFn&& compute) {
        const TileContext ctx{
            out_w,
            out_h,
            line_tag_,
            tile_tag_,
            static_cast<int>(std::lround(tile_thr * 1000.0)),
            static_cast<int>(std::lround(grow_thr * 1000.0)),
            static_cast<int>(std::lround(soil_thr * 1000.0)),
        };
        bool hit = false;
        auto res = tile_cache_.get_or_compute(frame, ctx, std::forward<ComputeFn>(compute), &hit);
        if (hit) ++stats_.tile_hits;
        else ++stats_.tile_misses;
        return res;
    }

private:
    struct LineContext {
        int out_w = 0;
        int out_h = 0;
        std::uintptr_t line_tag = 0;

        bool operator==(const LineContext&) const = default;
    };

    struct TileContext {
        int out_w = 0;
        int out_h = 0;
        std::uintptr_t line_tag = 0;
        std::uintptr_t tile_tag = 0;
        int tile_thr_milli = 0;
        int grow_thr_milli = 0;
        int soil_thr_milli = 0;

        bool operator==(const TileContext&) const = default;
    };

    std::uintptr_t line_tag_ = 0;
    std::uintptr_t tile_tag_ = 0;
    WoodcutFrameCache<InlandSegResult, LineContext> line_cache_;
    WoodcutFrameCache<ChopTileSegResult, TileContext> tile_cache_;
    WoodcutLineSceneCacheStats stats_{};
};

} // namespace petit::nav
