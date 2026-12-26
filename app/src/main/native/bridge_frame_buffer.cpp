#include "bridge_frame_buffer.h"

#include <android/bitmap.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>

#if defined(__ARM_NEON)

#include <arm_neon.h>

#endif

static FrameBuffer g_buffers[FRAME_BUFFER_COUNT] = {};
static std::atomic<int> g_buffer_states[FRAME_BUFFER_COUNT] = {
        FRAME_STATE_FREE, FRAME_STATE_FREE, FRAME_STATE_FREE
};
static std::atomic<int> g_reader_counts[FRAME_BUFFER_COUNT] = {0, 0, 0};
// 收尾超时仍有读/写持有者时隔离对应槽位，避免释放或复写仍在使用的缓冲造成 UAF
static std::atomic<bool> g_buffer_quarantined[FRAME_BUFFER_COUNT] = {false, false, false};
static std::atomic<FrameBuffer *> g_read_buffer{nullptr};
static constexpr int kFrameBufferReleaseTimeoutMs = 500;
static constexpr auto kFrameBufferReleasePollInterval = std::chrono::microseconds(500);
static std::atomic<int64_t> g_frame_count{0};
static std::atomic<bool> g_frame_buffers_initialized{false};
// ReleaseFrameBuffers 正在等的槽位，-1 为没在等
static std::atomic<int> g_release_slot{-1};
// 写者有两个：采集线程与 BlankFrame/SetFrameBufferDisplayGeneration。
// CommitWriteBuffer 先放开状态再发布，写者之间必须串行；读者不拿这把锁
static std::mutex g_write_mutex;

// 帧健康状态独立轻锁：仅拷贝 12 个标量，避免与写入锁/图像转换互相拖累，且保证快照无撕裂读
static std::mutex g_health_mutex;
static NativeFrameHealthSnapshot g_health_state{};
static std::atomic<int64_t> g_buffer_read_count{0};
static std::atomic<int64_t> g_display_generation{0};

// BGR24 即时转码开关：默认 false（全场景 Pull-on-Demand 惰性持有最新 1 张 AHardwareBuffer，
// 仅在 GetLockedPixels / GetLockedPixelsWithStamp / GetFrameHealthSnapshot 真正消费像素或内容统计时兑现，
// 消除 60fps 每帧 CPU AHardwareBuffer_lock + NEON RGBA->BGR24 盲转码带宽浪费）。
// 严格锁序：g_write_mutex -> g_deferred_mutex -> g_health_mutex（禁止反向拿锁）
static std::atomic<bool> g_bgr_consumer_active{false};
static std::atomic<bool> g_has_deferred_frame{false};
static std::mutex g_deferred_mutex;
static AHardwareBuffer *g_deferred_hb = nullptr;
static AHardwareBuffer *g_latest_preview_hb = nullptr;
static int64_t g_deferred_frame_seq = 0;
static int64_t g_deferred_frame_ms = 0;
static int64_t g_deferred_generation = 0;

static int64_t MonotonicNowNs() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
    }
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

static int64_t MonotonicNowMs() {
    return MonotonicNowNs() / 1000000LL;
}

struct SampledContentStats {
    uint8_t luma_min = 0;
    uint8_t luma_max = 0;
    uint8_t luma_mean = 0;
    bool is_solid_white = false;
    bool is_solid_black = false;
    uint64_t content_hash = 0;
};

// 仅在真实生产帧写入时做 32×18 网格轻量采样（<5us），区分纯白/纯黑/静态加载页，绝不在读缓存时计新帧
static SampledContentStats SampleBgrContentStats(const uint8_t *bgr, int width, int height) {
    SampledContentStats stats{};
    if (!bgr || width <= 0 || height <= 0) {
        return stats;
    }

    constexpr int kGridX = 32;
    constexpr int kGridY = 18;
    const int cols = std::min(width, kGridX);
    const int rows = std::min(height, kGridY);

    uint8_t minLuma = 255;
    uint8_t maxLuma = 0;
    uint64_t sumLuma = 0;
    uint64_t sampleCount = 0;
    bool allWhite = true;
    bool allBlack = true;
    uint64_t fnvHash = 14695981039346656037ULL;

    for (int gy = 0; gy < rows; ++gy) {
        const int y = (rows == 1) ? 0 : static_cast<int>((static_cast<int64_t>(gy) * (height - 1)) / (rows - 1));
        const uint8_t *rowPtr = bgr + static_cast<size_t>(y) * static_cast<size_t>(width) * 3;
        for (int gx = 0; gx < cols; ++gx) {
            const int x = (cols == 1) ? 0 : static_cast<int>((static_cast<int64_t>(gx) * (width - 1)) / (cols - 1));
            const uint8_t *px = rowPtr + static_cast<size_t>(x) * 3;
            const uint8_t b = px[0];
            const uint8_t g = px[1];
            const uint8_t r = px[2];

            const uint8_t luma = static_cast<uint8_t>((77u * r + 150u * g + 29u * b) >> 8);
            if (luma < minLuma) minLuma = luma;
            if (luma > maxLuma) maxLuma = luma;
            sumLuma += luma;
            ++sampleCount;

            if (b < 250 || g < 250 || r < 250) {
                allWhite = false;
            }
            if (b > 5 || g > 5 || r > 5) {
                allBlack = false;
            }

            // 量化高 5 位进内容摘要，容忍编码抖动同时区分画面变化与静态页
            const uint8_t qb = static_cast<uint8_t>(b & 0xF8);
            const uint8_t qg = static_cast<uint8_t>(g & 0xF8);
            const uint8_t qr = static_cast<uint8_t>(r & 0xF8);
            fnvHash = (fnvHash ^ qb) * 1099511628211ULL;
            fnvHash = (fnvHash ^ qg) * 1099511628211ULL;
            fnvHash = (fnvHash ^ qr) * 1099511628211ULL;
        }
    }

    stats.luma_min = sampleCount > 0 ? minLuma : 0;
    stats.luma_max = sampleCount > 0 ? maxLuma : 0;
    stats.luma_mean = sampleCount > 0 ? static_cast<uint8_t>(sumLuma / sampleCount) : 0;
    stats.is_solid_white = sampleCount > 0 && allWhite;
    stats.is_solid_black = sampleCount > 0 && allBlack;
    stats.content_hash = fnvHash;
    return stats;
}

static void ResetHealthStateLocked(int width, int height, int64_t generation) {
    g_health_state = NativeFrameHealthSnapshot{};
    g_health_state.produced_frame_seq = 0;
    g_health_state.last_new_frame_monotonic_ms = 0;
    g_health_state.frame_age_ms = -1;
    g_health_state.buffer_read_count = 0;
    g_health_state.display_generation = generation;
    g_health_state.width = width;
    g_health_state.height = height;
    g_health_state.is_blank_seeded = true;
}

bool IsValidFrameDimensions(int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    const uint64_t w = static_cast<uint64_t>(width);
    const uint64_t h = static_cast<uint64_t>(height);
    // 防止 FrameInfo.length (uint32_t) 或 RGBA8888 缓冲计算溢出
    if (w > static_cast<uint64_t>(INT_MAX) / 4ULL || h > static_cast<uint64_t>(INT_MAX) / 4ULL) {
        return false;
    }
    const uint64_t pixels = w * h;
    if (pixels > static_cast<uint64_t>(INT_MAX) / 4ULL) {
        return false;
    }
    return true;
}

static void ProcessFrameDataV2(
        const uint8_t *__restrict src,
        uint8_t *__restrict dst_bgr,
        int width,
        int height,
        int src_stride) {
    for (int y = 0; y < height; ++y) {
        const uint8_t *s = src + static_cast<size_t>(y) * src_stride;
        uint8_t *d3 = dst_bgr + static_cast<size_t>(y) * static_cast<size_t>(width) * 3;
        int x = 0;

#if defined(__ARM_NEON)
        for (; x <= width - 16; x += 16) {
            uint8x16x4_t rgba = vld4q_u8(s);
            s += 64;
            uint8x16x3_t bgr;
            bgr.val[0] = rgba.val[2];
            bgr.val[1] = rgba.val[1];
            bgr.val[2] = rgba.val[0];
            vst3q_u8(d3, bgr);
            d3 += 48;
        }
        for (; x <= width - 8; x += 8) {
            uint8x8x4_t rgba = vld4_u8(s);
            s += 32;
            uint8x8x3_t bgr;
            bgr.val[0] = rgba.val[2];
            bgr.val[1] = rgba.val[1];
            bgr.val[2] = rgba.val[0];
            vst3_u8(d3, bgr);
            d3 += 24;
        }
#endif
        for (; x < width; ++x) {
            d3[0] = s[2];
            d3[1] = s[1];
            d3[2] = s[0];
            s += 4;
            d3 += 3;
        }
    }
}

static int GetBufferIndex(FrameBuffer *buf) {
    return buf->index;
}

static void ReleaseBuffer(FrameBuffer *buf) {
    if (!buf) {
        return;
    }
    if (buf->bgr_data) {
        free(buf->bgr_data);
        buf->bgr_data = nullptr;
    }
    buf->width = 0;
    buf->height = 0;
    buf->bgr_size = 0;
    buf->frame_count = 0;
}

static void MarkBufferFree(FrameBuffer *buf) {
    int idx = GetBufferIndex(buf);
    if (idx >= 0) {
        g_buffer_states[idx].store(FRAME_STATE_FREE, std::memory_order_release);
    }
}

// 缓冲正在拆时不发布，返回 false
static bool CommitWriteBuffer(FrameBuffer *buf) {
    int idx = GetBufferIndex(buf);
    if (idx < 0) {
        return false;
    }
    g_buffer_states[idx].store(FRAME_STATE_FREE, std::memory_order_release);
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }
    g_read_buffer.store(buf, std::memory_order_release);
    return true;
}

static FrameBuffer *AcquireWriteBuffer() {
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return nullptr;
    }

    FrameBuffer *currentReadBuffer = g_read_buffer.load(std::memory_order_acquire);
    for (int i = 0; i < FRAME_BUFFER_COUNT; ++i) {
        if (g_buffer_quarantined[i].load(std::memory_order_acquire)) {
            continue;
        }
        FrameBuffer *candidate = &g_buffers[i];
        if (candidate == currentReadBuffer ||
            g_reader_counts[i].load(std::memory_order_acquire) > 0) {
            continue;
        }

        int expected = FRAME_STATE_FREE;
        if (!g_buffer_states[i].compare_exchange_strong(expected, FRAME_STATE_WRITING,
                                                        std::memory_order_seq_cst)) {
            continue;
        }

        // seq_cst 与 LockCurrentFrame / ReleaseFrameBuffers 构成 Dekker 双向屏障，杜绝 ARM64 弱序重排 UAF
        if (g_reader_counts[i].load(std::memory_order_seq_cst) > 0 ||
            g_read_buffer.load(std::memory_order_seq_cst) == candidate ||
            !g_frame_buffers_initialized.load(std::memory_order_seq_cst)) {
            g_buffer_states[i].store(FRAME_STATE_FREE, std::memory_order_seq_cst);
            continue;
        }
        return candidate;
    }
    return nullptr;
}

static constexpr int WRITE_BUFFER_ATTEMPTS = 20;
static constexpr auto WRITE_BUFFER_RETRY_INTERVAL = std::chrono::microseconds(500);

// 两块非当前缓冲都被读者占着时等一等：应用退出前的最后一帧丢了就没有下一帧来补
static FrameBuffer *AcquireWriteBufferPatiently() {
    for (int attempt = 0; attempt < WRITE_BUFFER_ATTEMPTS; ++attempt) {
        if (FrameBuffer *buf = AcquireWriteBuffer()) {
            return buf;
        }
        if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
            return nullptr;
        }
        std::this_thread::sleep_for(WRITE_BUFFER_RETRY_INTERVAL);
    }
    return nullptr;
}

static const FrameBuffer *LockCurrentFrame() {
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return nullptr;
    }

    for (int attempt = 0; attempt < 3; ++attempt) {
        FrameBuffer *frame = g_read_buffer.load(std::memory_order_acquire);
        if (!frame || frame->frame_count == 0) {
            return nullptr;
        }

        int idx = GetBufferIndex(frame);
        if (idx < 0) {
            return nullptr;
        }

        // 先以 seq_cst 递增读计数再核验初始化与当前读槽，防止 ARM64 读/写重排与 ReleaseFrameBuffers 错肩
        g_reader_counts[idx].fetch_add(1, std::memory_order_seq_cst);
        if (g_read_buffer.load(std::memory_order_seq_cst) != frame ||
            !g_frame_buffers_initialized.load(std::memory_order_seq_cst)) {
            g_reader_counts[idx].fetch_sub(1, std::memory_order_seq_cst);
            continue;
        }

        if (g_buffer_states[idx].load(std::memory_order_seq_cst) == FRAME_STATE_WRITING) {
            bool ready = false;
            for (int spin = 0; spin < 500; ++spin) {
                if (g_buffer_states[idx].load(std::memory_order_seq_cst) != FRAME_STATE_WRITING) {
                    ready = true;
                    break;
                }
            }
            if (!ready) {
                g_reader_counts[idx].fetch_sub(1, std::memory_order_seq_cst);
                return nullptr;
            }
        }

        return frame;
    }
    return nullptr;
}

static void UnlockFrame(const FrameBuffer *frame) {
    if (!frame) {
        return;
    }

    int idx = GetBufferIndex(const_cast<FrameBuffer *>(frame));
    if (idx >= 0) {
        g_reader_counts[idx].fetch_sub(1, std::memory_order_release);
    }
}

// 0 被 LockCurrentFrame 当成无效帧，黑帧要能被读到就得另取一个值
static constexpr int64_t BLANK_FRAME_COUNT = -1;

static void FillBlankFrame(FrameBuffer *buf) {
    memset(buf->bgr_data, 0, buf->bgr_size);
    buf->frame_count = BLANK_FRAME_COUNT;
    buf->display_generation = g_display_generation.load(std::memory_order_acquire);
    buf->monotonic_ns = -1;
    buf->is_blank_seeded = true;
}

static bool ClearDeferredHardwareBufferInternal(
        bool checkExpectedCount,
        int64_t expectedFrameCount,
        bool clearPreviewCache) {
    AHardwareBuffer *toReleaseDeferred = nullptr;
    AHardwareBuffer *toReleasePreview = nullptr;
    {
        std::lock_guard<std::mutex> dlock(g_deferred_mutex);
        if (checkExpectedCount &&
            g_frame_count.load(std::memory_order_acquire) != expectedFrameCount) {
            return false;
        }
        toReleaseDeferred = g_deferred_hb;
        g_deferred_hb = nullptr;
        g_deferred_frame_seq = 0;
        g_deferred_frame_ms = 0;
        g_deferred_generation = 0;
        g_has_deferred_frame.store(false, std::memory_order_release);
        if (clearPreviewCache) {
            toReleasePreview = g_latest_preview_hb;
            g_latest_preview_hb = nullptr;
        }
    }
    if (toReleaseDeferred) {
        AHardwareBuffer_release(toReleaseDeferred);
    }
    if (toReleasePreview) {
        AHardwareBuffer_release(toReleasePreview);
    }
    return toReleaseDeferred != nullptr;
}

static void UpdateLatestPreviewHardwareBuffer(AHardwareBuffer *buffer) {
    if (!buffer || !g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return;
    }
    AHardwareBuffer *previous = nullptr;
    {
        std::lock_guard<std::mutex> dlock(g_deferred_mutex);
        if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
            return;
        }
        AHardwareBuffer_acquire(buffer);
        previous = g_latest_preview_hb;
        g_latest_preview_hb = buffer;
    }
    if (previous) {
        AHardwareBuffer_release(previous);
    }
}

void ClearDeferredHardwareBuffer() {
    ClearDeferredHardwareBufferInternal(false, 0, true);
}

AHardwareBuffer *AcquireLatestPreviewHardwareBuffer() {
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> dlock(g_deferred_mutex);
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire) || !g_latest_preview_hb) {
        return nullptr;
    }
    AHardwareBuffer_acquire(g_latest_preview_hb);
    return g_latest_preview_hb;
}

void InitFrameBuffers(int width, int height) {
    if (g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        ReleaseFrameBuffers();
    }

    if (!IsValidFrameDimensions(width, height)) {
        LOGE("InitFrameBuffers: invalid dimensions %dx%d", width, height);
        return;
    }

    const size_t bgrSize = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    int seedIndex = -1;
    for (int i = 0; i < FRAME_BUFFER_COUNT; ++i) {
        if (g_buffer_quarantined[i].load(std::memory_order_acquire)) {
            if (g_buffer_states[i].load(std::memory_order_acquire) == FRAME_STATE_WRITING ||
                g_reader_counts[i].load(std::memory_order_acquire) > 0) {
                LOGW("InitFrameBuffers: slot=%d remains quarantined (state=%d readers=%d), skipping reallocation",
                     i, g_buffer_states[i].load(std::memory_order_acquire),
                     g_reader_counts[i].load(std::memory_order_acquire));
                continue;
            }
            // 先前超时隔离的槽位已无活跃持有者，可安全回收并重新分配
            g_buffer_quarantined[i].store(false, std::memory_order_release);
        }

        FrameBuffer &buf = g_buffers[i];
        ReleaseBuffer(&buf);
        if (posix_memalign(reinterpret_cast<void **>(&buf.bgr_data), 64, bgrSize) != 0) {
            LOGE("InitFrameBuffers: posix_memalign failed at index=%d", i);
            for (int j = 0; j <= i; ++j) {
                if (g_buffer_quarantined[j].load(std::memory_order_acquire)) {
                    continue;
                }
                ReleaseBuffer(&g_buffers[j]);
                g_buffer_states[j].store(FRAME_STATE_FREE, std::memory_order_release);
                g_reader_counts[j].store(0, std::memory_order_release);
            }
            g_read_buffer.store(nullptr, std::memory_order_release);
            g_frame_count.store(0, std::memory_order_release);
            return;
        }

        buf.index = i;
        buf.width = width;
        buf.height = height;
        buf.bgr_size = bgrSize;
        buf.frame_count = 0;
        g_buffer_states[i].store(FRAME_STATE_FREE, std::memory_order_release);
        g_reader_counts[i].store(0, std::memory_order_release);
        if (seedIndex < 0) {
            seedIndex = i;
        }
    }

    if (seedIndex < 0) {
        LOGE("InitFrameBuffers: all frame buffer slots are quarantined, aborting init");
        g_read_buffer.store(nullptr, std::memory_order_release);
        g_frame_count.store(0, std::memory_order_release);
        return;
    }

    FrameBuffer &seed = g_buffers[seedIndex];
    FillBlankFrame(&seed);
    g_read_buffer.store(&seed, std::memory_order_release);
    g_frame_count.store(0, std::memory_order_release);
    g_buffer_read_count.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        ResetHealthStateLocked(width, height, g_display_generation.load(std::memory_order_acquire));
    }
    g_frame_buffers_initialized.store(true, std::memory_order_release);
    LOGI("InitFrameBuffers: Success %dx%d, seeded a blank frame", width, height);
}

void ReleaseFrameBuffers() {
    g_frame_buffers_initialized.store(false, std::memory_order_seq_cst);
    ClearDeferredHardwareBuffer();
    g_read_buffer.store(nullptr, std::memory_order_seq_cst);

    const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(kFrameBufferReleaseTimeoutMs);
    for (int i = 0; i < FRAME_BUFFER_COUNT; ++i) {
        g_release_slot.store(i, std::memory_order_release);
        bool slotIdle = false;
        while (true) {
            if (g_buffer_states[i].load(std::memory_order_seq_cst) != FRAME_STATE_WRITING &&
                g_reader_counts[i].load(std::memory_order_seq_cst) <= 0) {
                slotIdle = true;
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            // 用单调时钟截止 + 短暂休眠退让取代 yield() 忙等，防止收尾自旋卡死
            std::this_thread::sleep_for(kFrameBufferReleasePollInterval);
        }

        if (slotIdle) {
            ReleaseBuffer(&g_buffers[i]);
            g_buffer_states[i].store(FRAME_STATE_FREE, std::memory_order_release);
            g_reader_counts[i].store(0, std::memory_order_release);
            g_buffer_quarantined[i].store(false, std::memory_order_release);
        } else {
            // 超时仍有读/写占用：安全隔离该槽位，不释放其像素缓冲以免触发 UAF
            g_buffer_quarantined[i].store(true, std::memory_order_release);
            LOGE("ReleaseFrameBuffers: slot=%d still busy after %dms (state=%d readers=%d), quarantining to avoid UAF",
                 i, kFrameBufferReleaseTimeoutMs,
                 g_buffer_states[i].load(std::memory_order_acquire),
                 g_reader_counts[i].load(std::memory_order_acquire));
        }
    }
    g_release_slot.store(-1, std::memory_order_release);

    g_read_buffer.store(nullptr, std::memory_order_release);
    g_frame_count.store(0, std::memory_order_release);
    g_buffer_read_count.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        ResetHealthStateLocked(0, 0, g_display_generation.load(std::memory_order_acquire));
    }
}

void SetFrameBufferDisplayGeneration(int64_t generation) {
    const int64_t normalized = generation > 0 ? generation : 0;
    std::lock_guard<std::mutex> wlock(g_write_mutex);
    const int64_t prev = g_display_generation.exchange(normalized, std::memory_order_acq_rel);
    if (prev == normalized) {
        return;
    }

    // 切换显示代次时必须作废旧代次缓存帧，避免新代次读到上一块屏的残留像素
    ClearDeferredHardwareBuffer();
    int activeW = 0;
    int activeH = 0;
    if (g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        if (FrameBuffer *blank = AcquireWriteBufferPatiently()) {
            activeW = blank->width;
            activeH = blank->height;
            FillBlankFrame(blank);
            CommitWriteBuffer(blank);
        }
    }
    g_frame_count.store(0, std::memory_order_release);
    g_buffer_read_count.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        if (activeW == 0 && activeH == 0) {
            activeW = g_health_state.width;
            activeH = g_health_state.height;
        }
        ResetHealthStateLocked(activeW, activeH, normalized);
    }
}

int64_t GetFrameBufferDisplayGeneration() {
    return g_display_generation.load(std::memory_order_acquire);
}

std::string DescribeFrameBufferRelease() {
    const int slot = g_release_slot.load(std::memory_order_acquire);
    if (slot < 0 || slot >= FRAME_BUFFER_COUNT) {
        return {};
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "slot=%d state=%d readers=%d", slot,
             g_buffer_states[slot].load(std::memory_order_acquire),
             g_reader_counts[slot].load(std::memory_order_acquire));
    return buf;
}

// 调用方须持有 g_write_mutex；incrementFrameCount=false 用于惰性兑现（帧到达时已计过数，绝不重复递增）
static bool ConvertHardwareBufferToFrameLocked(
        AHardwareBuffer *buffer,
        bool incrementFrameCount,
        int64_t deferredSeq,
        int64_t deferredTimestampMs,
        int64_t expectedGeneration) {
    if (!buffer || !g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }
    if (expectedGeneration >= 0 &&
        g_display_generation.load(std::memory_order_acquire) != expectedGeneration) {
        return false;
    }

    FrameBuffer *target = AcquireWriteBufferPatiently();
    if (!target) {
        return false;
    }

    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    if (desc.width < static_cast<uint32_t>(target->width) ||
        desc.height < static_cast<uint32_t>(target->height) ||
        desc.stride < static_cast<uint32_t>(target->width) ||
        desc.stride > static_cast<uint32_t>(INT_MAX / 4)) {
        LOGW("ConvertHardwareBufferToFrameLocked: buffer %ux%u(stride=%u) invalid for target %dx%d",
             desc.width, desc.height, desc.stride, target->width, target->height);
        MarkBufferFree(target);
        return false;
    }

    void *srcAddr = nullptr;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr,
                             &srcAddr) != 0 || !srcAddr) {
        MarkBufferFree(target);
        return false;
    }

    ProcessFrameDataV2(static_cast<uint8_t *>(srcAddr), target->bgr_data, target->width,
                       target->height, static_cast<int>(desc.stride) * 4);
    AHardwareBuffer_unlock(buffer, nullptr);

    const SampledContentStats stats = SampleBgrContentStats(target->bgr_data, target->width, target->height);
    const int64_t seq = incrementFrameCount
            ? (g_frame_count.fetch_add(1, std::memory_order_acq_rel) + 1)
            : deferredSeq;
    const int64_t nowNs = incrementFrameCount ? MonotonicNowNs() : (deferredTimestampMs * 1000000LL);
    const int64_t nowMs = nowNs / 1000000LL;
    const int64_t activeGen = g_display_generation.load(std::memory_order_acquire);
    target->frame_count = seq > 0 ? seq : 1;
    target->display_generation = (expectedGeneration >= 0) ? expectedGeneration : activeGen;
    target->monotonic_ns = nowNs;
    target->is_blank_seeded = false;

    if (!CommitWriteBuffer(target)) {
        return false;
    }

    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        if (expectedGeneration < 0 || g_health_state.display_generation == expectedGeneration) {
            if (seq >= g_health_state.produced_frame_seq) {
                g_health_state.produced_frame_seq = seq;
                g_health_state.last_new_frame_monotonic_ms = nowMs;
            }
            g_health_state.width = target->width;
            g_health_state.height = target->height;
            g_health_state.display_generation = activeGen;
            g_health_state.luma_min = stats.luma_min;
            g_health_state.luma_max = stats.luma_max;
            g_health_state.luma_mean = stats.luma_mean;
            g_health_state.is_solid_white = stats.is_solid_white;
            g_health_state.is_solid_black = stats.is_solid_black;
            g_health_state.is_blank_seeded = false;
            g_health_state.content_hash = stats.content_hash;
        }
    }
    return true;
}

bool WriteHardwareBufferToFrame(AHardwareBuffer *buffer) {
    if (!buffer || !g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_write_mutex);
    // 正在实时写入最新帧，顺手释放任何残留的旧惰性缓冲并刷新预览静止帧缓存
    ClearDeferredHardwareBufferInternal(false, 0, false);
    const bool written = ConvertHardwareBufferToFrameLocked(buffer, true, 0, 0, -1);
    if (written) {
        UpdateLatestPreviewHardwareBuffer(buffer);
    }
    return written;
}

bool OnCapturedHardwareBuffer(AHardwareBuffer *buffer) {
    if (!buffer || !g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_bgr_consumer_active.load(std::memory_order_acquire)) {
        return WriteHardwareBufferToFrame(buffer);
    }

    AHardwareBuffer *previous = nullptr;
    AHardwareBuffer *previousPreview = nullptr;
    int64_t seq = 0;
    int64_t nowMs = 0;
    int64_t gen = 0;
    bool switchedToActive = false;
    {
        std::lock_guard<std::mutex> dlock(g_deferred_mutex);
        if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
            return false;
        }
        // 在锁内二次检查，与 SetBgrConsumerActive(true) 建立全序，避免切换边界漏兑现
        if (g_bgr_consumer_active.load(std::memory_order_acquire)) {
            switchedToActive = true;
        } else {
            AHardwareBuffer_acquire(buffer);
            previous = g_deferred_hb;
            AHardwareBuffer_acquire(buffer);
            previousPreview = g_latest_preview_hb;
            seq = g_frame_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            nowMs = MonotonicNowMs();
            gen = g_display_generation.load(std::memory_order_acquire);
            g_deferred_hb = buffer;
            g_latest_preview_hb = buffer;
            g_deferred_frame_seq = seq;
            g_deferred_frame_ms = nowMs;
            g_deferred_generation = gen;
            g_has_deferred_frame.store(true, std::memory_order_release);
        }
    }

    if (previous) {
        AHardwareBuffer_release(previous);
    }
    if (previousPreview) {
        AHardwareBuffer_release(previousPreview);
    }
    if (switchedToActive) {
        return WriteHardwareBufferToFrame(buffer);
    }

    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        if (g_health_state.display_generation == gen && seq >= g_health_state.produced_frame_seq) {
            g_health_state.produced_frame_seq = seq;
            g_health_state.last_new_frame_monotonic_ms = nowMs;
            g_health_state.is_blank_seeded = false;
        }
    }
    return true;
}

bool MaterializeDeferredHardwareBuffer() {
    if (!g_has_deferred_frame.load(std::memory_order_acquire) ||
        !g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> wlock(g_write_mutex);
    AHardwareBuffer *hb = nullptr;
    int64_t seq = 0;
    int64_t tsMs = 0;
    int64_t gen = 0;
    {
        std::lock_guard<std::mutex> dlock(g_deferred_mutex);
        hb = g_deferred_hb;
        seq = g_deferred_frame_seq;
        tsMs = g_deferred_frame_ms;
        gen = g_deferred_generation;
        g_deferred_hb = nullptr;
        g_deferred_frame_seq = 0;
        g_deferred_frame_ms = 0;
        g_deferred_generation = 0;
        g_has_deferred_frame.store(false, std::memory_order_release);
    }
    if (!hb) {
        return false;
    }

    const bool ok = ConvertHardwareBufferToFrameLocked(hb, false, seq, tsMs, gen);
    AHardwareBuffer_release(hb);
    return ok;
}

void SetBgrConsumerActive(bool active) {
    bool needMaterialize = false;
    {
        // 在 g_deferred_mutex 内更新开关并读取状态，与 OnCapturedHardwareBuffer 形成严格全序
        std::lock_guard<std::mutex> dlock(g_deferred_mutex);
        g_bgr_consumer_active.store(active, std::memory_order_release);
        needMaterialize = active && (g_deferred_hb != nullptr);
    }
    if (needMaterialize) {
        MaterializeDeferredHardwareBuffer();
    }
}

bool IsBgrConsumerActive() {
    return g_bgr_consumer_active.load(std::memory_order_acquire);
}

int64_t GetFrameCount() {
    return g_frame_count.load(std::memory_order_acquire);
}

BRIDGE_API NativeFrameHealthSnapshot GetFrameHealthSnapshot() {
    // 惰性模式下 StaleFrameGuard 等健康查询需要真实亮度/纯白/内容哈希统计，在拿 g_health_mutex 前按需兑现最新帧（保持锁序）
    if (g_has_deferred_frame.load(std::memory_order_acquire)) {
        MaterializeDeferredHardwareBuffer();
    }
    std::lock_guard<std::mutex> hlock(g_health_mutex);
    NativeFrameHealthSnapshot snap = g_health_state;
    snap.buffer_read_count = g_buffer_read_count.load(std::memory_order_acquire);
    snap.display_generation = g_display_generation.load(std::memory_order_acquire);
    if (snap.produced_frame_seq <= 0 || snap.last_new_frame_monotonic_ms <= 0 || snap.is_blank_seeded) {
        snap.frame_age_ms = -1;
    } else {
        const int64_t delta = MonotonicNowMs() - snap.last_new_frame_monotonic_ms;
        snap.frame_age_ms = delta >= 0 ? delta : 0;
    }
    return snap;
}

void FillFrameHealthMetrics12(int64_t out12[12]) {
    const NativeFrameHealthSnapshot snap = GetFrameHealthSnapshot();
    int64_t flags = 0;
    if (snap.is_solid_white) flags |= FRAME_HEALTH_FLAG_SOLID_WHITE;
    if (snap.is_solid_black) flags |= FRAME_HEALTH_FLAG_SOLID_BLACK;
    if (snap.is_blank_seeded) flags |= FRAME_HEALTH_FLAG_BLANK_SEEDED;

    out12[0] = snap.produced_frame_seq;
    out12[1] = snap.last_new_frame_monotonic_ms;
    out12[2] = snap.frame_age_ms;
    out12[3] = snap.buffer_read_count;
    out12[4] = snap.display_generation;
    out12[5] = static_cast<int64_t>(snap.width);
    out12[6] = static_cast<int64_t>(snap.height);
    out12[7] = static_cast<int64_t>(snap.luma_min);
    out12[8] = static_cast<int64_t>(snap.luma_max);
    out12[9] = static_cast<int64_t>(snap.luma_mean);
    out12[10] = flags;
    out12[11] = static_cast<int64_t>(snap.content_hash);
}

bool BlankFrame(int64_t expectedFrameCount) {
    if (!g_frame_buffers_initialized.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_write_mutex);
    // 调用方下结论之后来过真帧：那一帧才是屏上现在的样子，盖成黑帧它又不再重绘就一直黑下去
    if (g_frame_count.load(std::memory_order_acquire) != expectedFrameCount) {
        return false;
    }

    const FrameBuffer *current = LockCurrentFrame();
    if (!current) {
        return false;
    }
    const bool alreadyBlank = current->frame_count == BLANK_FRAME_COUNT;
    UnlockFrame(current);

    // 纯预览跳过转码时三缓冲仍停在初始黑帧，但 g_deferred_hb 可能持有真帧；
    // 需在校验帧计数未变的前提下同步清掉它与预览静止帧缓存，否则后续截图或新挂载 Surface 会吐出旧帧
    const bool hadDeferred = ClearDeferredHardwareBufferInternal(true, expectedFrameCount, true);
    if (g_frame_count.load(std::memory_order_acquire) != expectedFrameCount) {
        return false;
    }
    if (alreadyBlank && !hadDeferred) {
        return false;
    }

    if (!alreadyBlank) {
        FrameBuffer *blank = AcquireWriteBufferPatiently();
        if (!blank) {
            return false;
        }
        // 不动 g_frame_count：awaitFirstFrame 与帧健康都拿它当「来过真帧」
        FillBlankFrame(blank);
        if (!CommitWriteBuffer(blank)) {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> hlock(g_health_mutex);
        // 二次核对帧号未推进，防止惰性采集线程在 ClearDeferred 后新来一帧时被错误标回黑帧
        if (g_frame_count.load(std::memory_order_acquire) != expectedFrameCount) {
            return false;
        }
        g_health_state.is_blank_seeded = true;
    }
    return true;
}

BRIDGE_API FrameInfoV2 GetLockedPixelsWithStamp() {
    if (g_has_deferred_frame.load(std::memory_order_acquire)) {
        MaterializeDeferredHardwareBuffer();
    }
    FrameInfoV2 result{};
    result.protocol_version = FRAME_STAMP_PROTOCOL_VERSION;
    result.stamp.protocol_version = FRAME_STAMP_PROTOCOL_VERSION;
    result.stamp.flags = 0u;
    result.stamp.generation = -1;
    result.stamp.monotonic_ns = -1;
    result.stamp.frame_seq = -1;

    const FrameBuffer *frame = LockCurrentFrame();
    if (!frame) {
        return result;
    }
    if (!frame->bgr_data) {
        UnlockFrame(frame);
        return result;
    }

    g_buffer_read_count.fetch_add(1, std::memory_order_relaxed);
    result.base.width = frame->width;
    result.base.height = frame->height;
    result.base.stride = frame->width * 3;
    result.base.length = static_cast<uint32_t>(frame->bgr_size);
    result.base.data = frame->bgr_data;
    result.base.frame_ref = const_cast<FrameBuffer *>(frame);

    result.stamp.generation = frame->display_generation;
    result.stamp.monotonic_ns = frame->monotonic_ns;
    result.stamp.frame_seq = frame->frame_count;
    result.stamp.flags = FRAME_STAMP_FLAG_VALID |
                         (frame->is_blank_seeded ? FRAME_STAMP_FLAG_BLANK_SEEDED : 0u);
    return result;
}

BRIDGE_API int GetLatestFrameStamp(FrameStamp *out_stamp) {
    if (!out_stamp) {
        return -1;
    }
    out_stamp->protocol_version = FRAME_STAMP_PROTOCOL_VERSION;
    out_stamp->flags = 0u;
    out_stamp->generation = -1;
    out_stamp->monotonic_ns = -1;
    out_stamp->frame_seq = -1;

    std::lock_guard<std::mutex> hlock(g_health_mutex);
    out_stamp->generation = g_health_state.display_generation;
    out_stamp->frame_seq = g_health_state.produced_frame_seq;
    if (g_health_state.last_new_frame_monotonic_ms > 0) {
        out_stamp->monotonic_ns = g_health_state.last_new_frame_monotonic_ms * 1000000LL;
        out_stamp->flags |= FRAME_STAMP_FLAG_VALID;
    }
    if (g_health_state.is_blank_seeded) {
        out_stamp->flags |= FRAME_STAMP_FLAG_BLANK_SEEDED;
    }
    return 0;
}

BRIDGE_API FrameInfo GetLockedPixels() {
    if (g_has_deferred_frame.load(std::memory_order_acquire)) {
        MaterializeDeferredHardwareBuffer();
    }
    FrameInfo result{};
    const FrameBuffer *frame = LockCurrentFrame();
    if (!frame) {
        return result;
    }

    if (!frame->bgr_data) {
        UnlockFrame(frame);
        return result;
    }

    // 仅增加读缓存计数，绝不递增 g_frame_count（区分重复读缓存与真实新帧）
    g_buffer_read_count.fetch_add(1, std::memory_order_relaxed);

    result.width = frame->width;
    result.height = frame->height;
    result.stride = frame->width * 3;
    result.length = static_cast<uint32_t>(frame->bgr_size);
    result.data = frame->bgr_data;
    result.frame_ref = const_cast<FrameBuffer *>(frame);
    return result;
}

BRIDGE_API int UnlockPixels(FrameInfo info) {
    if (info.frame_ref) {
        UnlockFrame(reinterpret_cast<const FrameBuffer *>(info.frame_ref));
    }
    return 0;
}

static jobject BuildArgb8888BitmapFromBgr(JNIEnv *env, const uint8_t *bgr, int width, int height) {
    jclass bitmapClass = env->FindClass("android/graphics/Bitmap");
    jclass configClass = env->FindClass("android/graphics/Bitmap$Config");
    if (!bitmapClass || !configClass) {
        env->ExceptionClear();
        return nullptr;
    }

    jfieldID argb8888Field = env->GetStaticFieldID(
            configClass, "ARGB_8888", "Landroid/graphics/Bitmap$Config;");
    jmethodID createBitmapMethod = env->GetStaticMethodID(
            bitmapClass, "createBitmap",
            "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;");
    if (!argb8888Field || !createBitmapMethod) {
        env->ExceptionClear();
        return nullptr;
    }

    jobject argb8888Config = env->GetStaticObjectField(configClass, argb8888Field);
    if (!argb8888Config) {
        env->ExceptionClear();
        return nullptr;
    }

    jobject bitmap = env->CallStaticObjectMethod(bitmapClass, createBitmapMethod, width, height,
                                                 argb8888Config);
    if (env->ExceptionCheck()) {
        // createBitmap 可能因 OOM 抛异常，清除后按失败处理
        env->ExceptionClear();
        return nullptr;
    }
    if (!bitmap) {
        return nullptr;
    }

    void *pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS ||
        !pixels) {
        return nullptr;
    }

    AndroidBitmapInfo info;
    if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.width < static_cast<uint32_t>(width) ||
        info.height < static_cast<uint32_t>(height) ||
        info.stride < static_cast<uint32_t>(width) * 4u) {
        AndroidBitmap_unlockPixels(env, bitmap);
        return nullptr;
    }

    uint8_t *dst = static_cast<uint8_t *>(pixels);
    const uint8_t *src = bgr;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            dst[x * 4 + 0] = src[x * 3 + 2];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 0];
            dst[x * 4 + 3] = 255;
        }
        dst += info.stride;
        src += static_cast<size_t>(width) * 3;
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    return bitmap;
}

jobject CreateFrameBufferBitmap(JNIEnv *env) {
    FrameInfo frame = GetLockedPixels();
    const uint64_t expectedLen = static_cast<uint64_t>(frame.width) * static_cast<uint64_t>(frame.height) * 3ULL;
    if (!frame.data || frame.width == 0 || frame.height == 0 || frame.length == 0 ||
        static_cast<uint64_t>(frame.length) < expectedLen) {
        UnlockPixels(frame);
        return nullptr;
    }

    // 拷出 BGR 数据后立即解锁，把持锁时间压到一次 memcpy，避免和采集 / MAA core 抢缓冲区
    auto *bgrCopy = static_cast<uint8_t *>(malloc(frame.length));
    if (!bgrCopy) {
        UnlockPixels(frame);
        return nullptr;
    }
    memcpy(bgrCopy, frame.data, frame.length);
    const int width = static_cast<int>(frame.width);
    const int height = static_cast<int>(frame.height);
    UnlockPixels(frame);

    // 此时已不持有帧锁，bitmap 分配/转换不再阻塞采集
    jobject bitmap = BuildArgb8888BitmapFromBgr(env, bgrCopy, width, height);
    free(bgrCopy);
    return bitmap;
}
