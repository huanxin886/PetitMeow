#include "bridge_frame_buffer.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

struct AHardwareBuffer {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> rgba;
    std::atomic<int> refs{1};
};

namespace {

std::atomic<int> g_live_buffers{0};
std::atomic<int> g_lock_calls{0};

AHardwareBuffer* CreateStubBuffer(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b) {
    auto* hb = new AHardwareBuffer();
    hb->width = width;
    hb->height = height;
    hb->stride = width;
    hb->rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    for (size_t i = 0; i < static_cast<size_t>(width) * static_cast<size_t>(height); ++i) {
        hb->rgba[i * 4 + 0] = r;
        hb->rgba[i * 4 + 1] = g;
        hb->rgba[i * 4 + 2] = b;
        hb->rgba[i * 4 + 3] = 255u;
    }
    g_live_buffers.fetch_add(1, std::memory_order_relaxed);
    return hb;
}

#define CHECK_TRUE(cond)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "CHECK_TRUE failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(lhs, rhs)                                                                         \
    do {                                                                                           \
        const auto _l = (lhs);                                                                     \
        const auto _r = (rhs);                                                                     \
        if (_l != _r) {                                                                            \
            std::fprintf(stderr, "CHECK_EQ failed at %s:%d: %s != %s (%lld vs %lld)\n",            \
                         __FILE__, __LINE__, #lhs, #rhs,                                           \
                         static_cast<long long>(_l), static_cast<long long>(_r));                  \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

void TestDefaultPullOnDemandZeroLockAt60Fps() {
    g_lock_calls.store(0, std::memory_order_relaxed);
    InitFrameBuffers(16, 16);
    SetFrameBufferDisplayGeneration(1);

    // 默认必须为 Pull-on-Demand (false)
    CHECK_TRUE(!IsBgrConsumerActive());

    // 连续推送 60 帧：绝不触发任何 AHardwareBuffer_lock 或 NEON 转码，且旧帧立即释放
    for (int i = 1; i <= 60; ++i) {
        auto* hb = CreateStubBuffer(16, 16, static_cast<uint8_t>(i), static_cast<uint8_t>(i + 10),
                                    static_cast<uint8_t>(i + 20));
        CHECK_TRUE(OnCapturedHardwareBuffer(hb));
        AHardwareBuffer_release(hb);
    }

    CHECK_EQ(g_lock_calls.load(), 0);
    CHECK_EQ(GetFrameCount(), 60LL);
    // 仅保留最新 1 张 AHardwareBuffer（由 deferred + latest_preview 共持）
    CHECK_EQ(g_live_buffers.load(), 1);

    // GetLockedPixelsWithStamp 首次按需兑现最新第 60 帧，BGR 通道顺序正确
    const FrameInfoV2 f1 = GetLockedPixelsWithStamp();
    CHECK_EQ(g_lock_calls.load(), 1);
    CHECK_TRUE(f1.base.data != nullptr);
    CHECK_EQ(f1.base.width, 16u);
    CHECK_EQ(f1.base.height, 16u);
    CHECK_EQ(f1.stamp.frame_seq, 60LL);
    CHECK_EQ(f1.stamp.generation, 1LL);
    const auto* bgr = static_cast<const uint8_t*>(f1.base.data);
    CHECK_EQ(bgr[0], static_cast<uint8_t>(80));  // B = i + 20
    CHECK_EQ(bgr[1], static_cast<uint8_t>(70));  // G = i + 10
    CHECK_EQ(bgr[2], static_cast<uint8_t>(60));  // R = i
    UnlockPixels(f1.base);

    // 无新帧时再次 GetLockedPixels 不重复 lock/转码
    const FrameInfo f2 = GetLockedPixels();
    CHECK_EQ(g_lock_calls.load(), 1);
    CHECK_TRUE(f2.data != nullptr);
    UnlockPixels(f2);

    ReleaseFrameBuffers();
    CHECK_EQ(g_live_buffers.load(), 0);
}

void TestHealthCheckMaterializesDeferredSolidWhiteAndBlankRace() {
    g_lock_calls.store(0, std::memory_order_relaxed);
    InitFrameBuffers(16, 16);
    SetFrameBufferDisplayGeneration(2);

    // 初始黑帧快照：无生产帧、frame_age_ms == -1
    const NativeFrameHealthSnapshot initial = GetFrameHealthSnapshot();
    CHECK_EQ(initial.produced_frame_seq, 0LL);
    CHECK_EQ(initial.frame_age_ms, -1LL);
    CHECK_TRUE(initial.is_blank_seeded);
    CHECK_EQ(g_lock_calls.load(), 0);

    // 惰性推入纯白帧（从未调用 GetLockedPixels），StaleFrameGuard 调 GetFrameHealthSnapshot 必须真实检出纯白
    auto* white = CreateStubBuffer(16, 16, 255, 255, 255);
    CHECK_TRUE(OnCapturedHardwareBuffer(white));
    AHardwareBuffer_release(white);
    CHECK_EQ(g_lock_calls.load(), 0);

    const NativeFrameHealthSnapshot whiteSnap = GetFrameHealthSnapshot();
    CHECK_EQ(g_lock_calls.load(), 1);
    CHECK_EQ(whiteSnap.produced_frame_seq, 1LL);
    CHECK_TRUE(!whiteSnap.is_blank_seeded);
    CHECK_TRUE(whiteSnap.frame_age_ms >= 0);
    CHECK_TRUE(whiteSnap.is_solid_white);
    CHECK_TRUE(!whiteSnap.is_solid_black);
    CHECK_EQ(whiteSnap.luma_mean, 255u);

    // 静止无新帧时再次 GetFrameHealthSnapshot 不重复 lock
    const NativeFrameHealthSnapshot whiteSnap2 = GetFrameHealthSnapshot();
    CHECK_EQ(g_lock_calls.load(), 1);
    CHECK_TRUE(whiteSnap2.is_solid_white);

    // 惰性推入非纯色新帧后，BlankFrame(错误帧号) 必须拒绝，BlankFrame(正确帧号) 必须清掉惰性帧并标黑
    auto* colorful = CreateStubBuffer(16, 16, 40, 120, 200);
    CHECK_TRUE(OnCapturedHardwareBuffer(colorful));
    AHardwareBuffer_release(colorful);
    CHECK_TRUE(!BlankFrame(1));
    CHECK_TRUE(BlankFrame(2));
    const NativeFrameHealthSnapshot blankSnap = GetFrameHealthSnapshot();
    CHECK_TRUE(blankSnap.is_blank_seeded);
    CHECK_EQ(blankSnap.frame_age_ms, -1LL);

    // 切换显示代次必须作废旧代次惰性帧
    auto* oldGenFrame = CreateStubBuffer(16, 16, 10, 20, 30);
    CHECK_TRUE(OnCapturedHardwareBuffer(oldGenFrame));
    AHardwareBuffer_release(oldGenFrame);
    SetFrameBufferDisplayGeneration(3);
    const NativeFrameHealthSnapshot newGenSnap = GetFrameHealthSnapshot();
    CHECK_EQ(newGenSnap.display_generation, 3LL);
    CHECK_EQ(newGenSnap.produced_frame_seq, 0LL);
    CHECK_TRUE(newGenSnap.is_blank_seeded);
    CHECK_EQ(g_live_buffers.load(), 0);

    ReleaseFrameBuffers();
    CHECK_EQ(g_live_buffers.load(), 0);
}

void TestConcurrentProducerConsumerAndHealthStress() {
    g_lock_calls.store(0, std::memory_order_relaxed);
    InitFrameBuffers(32, 18);
    SetFrameBufferDisplayGeneration(4);

    std::atomic<bool> done{false};
    constexpr int kTotalFrames = 240;

    std::thread producer([&]() {
        for (int i = 1; i <= kTotalFrames; ++i) {
            const uint8_t v = static_cast<uint8_t>((i * 7) & 0xFF);
            auto* hb = CreateStubBuffer(32, 18, v, static_cast<uint8_t>(v ^ 0x55),
                                        static_cast<uint8_t>(255 - v));
            CHECK_TRUE(OnCapturedHardwareBuffer(hb));
            AHardwareBuffer_release(hb);
            if ((i % 8) == 0) {
                std::this_thread::yield();
            }
        }
        done.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        int64_t lastSeq = 0;
        while (!done.load(std::memory_order_acquire)) {
            const FrameInfoV2 info = GetLockedPixelsWithStamp();
            if (info.base.data != nullptr) {
                if (info.stamp.frame_seq > 0) {
                    CHECK_TRUE(info.stamp.frame_seq >= lastSeq);
                    lastSeq = info.stamp.frame_seq;
                }
                UnlockPixels(info.base);
            }
            std::this_thread::yield();
        }
    });

    std::thread health([&]() {
        while (!done.load(std::memory_order_acquire)) {
            const NativeFrameHealthSnapshot snap = GetFrameHealthSnapshot();
            CHECK_EQ(snap.display_generation, 4LL);
            std::this_thread::yield();
        }
    });

    producer.join();
    consumer.join();
    health.join();

    CHECK_EQ(GetFrameCount(), static_cast<int64_t>(kTotalFrames));
    // 最终一次拉取必能看到最新帧
    const FrameInfoV2 finalFrame = GetLockedPixelsWithStamp();
    CHECK_TRUE(finalFrame.base.data != nullptr);
    CHECK_EQ(finalFrame.stamp.frame_seq, static_cast<int64_t>(kTotalFrames));
    UnlockPixels(finalFrame.base);

    ReleaseFrameBuffers();
    CHECK_EQ(g_live_buffers.load(), 0);
}

}  // namespace

void AHardwareBuffer_acquire(AHardwareBuffer* buffer) {
    if (buffer) {
        buffer->refs.fetch_add(1, std::memory_order_relaxed);
    }
}

void AHardwareBuffer_release(AHardwareBuffer* buffer) {
    if (buffer && buffer->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        g_live_buffers.fetch_sub(1, std::memory_order_relaxed);
        delete buffer;
    }
}

void AHardwareBuffer_describe(const AHardwareBuffer* buffer, AHardwareBuffer_Desc* outDesc) {
    if (!buffer || !outDesc) return;
    std::memset(outDesc, 0, sizeof(*outDesc));
    outDesc->width = buffer->width;
    outDesc->height = buffer->height;
    outDesc->stride = buffer->stride;
}

int AHardwareBuffer_lock(AHardwareBuffer* buffer, uint64_t, int32_t, const ARect*,
                         void** outVirtualAddress) {
    if (!buffer || !outVirtualAddress) return -1;
    g_lock_calls.fetch_add(1, std::memory_order_relaxed);
    *outVirtualAddress = buffer->rgba.data();
    return 0;
}

int AHardwareBuffer_unlock(AHardwareBuffer*, int32_t*) {
    return 0;
}

int main() {
    TestDefaultPullOnDemandZeroLockAt60Fps();
    TestHealthCheckMaterializesDeferredSolidWhiteAndBlankRace();
    TestConcurrentProducerConsumerAndHealthStress();
    std::printf("test_deferred_frame_buffer: all checks passed\n");
    return 0;
}
