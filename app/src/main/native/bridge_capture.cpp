#include "bridge_capture.h"

#include "bridge_frame_buffer.h"
#include "bridge_preview.h"
#include "preview_contract.h"
#include "preview_telemetry.h"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

namespace {

using namespace petit::preview;

using AImageGetDataSpaceFn = media_status_t (*)(const AImage *, int32_t *);
using AImageReaderSetBufferRemovedListenerFn =
        media_status_t (*)(AImageReader *, AImageReader_BufferRemovedListener *);

struct OptionalMediaApi {
    AImageGetDataSpaceFn getDataSpace = nullptr;
    AImageReaderSetBufferRemovedListenerFn setBufferRemovedListener = nullptr;
};

const OptionalMediaApi &GetOptionalMediaApi() {
    static const OptionalMediaApi api = [] {
        OptionalMediaApi resolved{};
        resolved.getDataSpace = reinterpret_cast<AImageGetDataSpaceFn>(
                dlsym(RTLD_DEFAULT, "AImage_getDataSpace"));
        resolved.setBufferRemovedListener = reinterpret_cast<AImageReaderSetBufferRemovedListenerFn>(
                dlsym(RTLD_DEFAULT, "AImageReader_setBufferRemovedListener"));
        return resolved;
    }();
    return api;
}

void ReleaseCapturedImage(AImage *image) {
    if (!image) {
        return;
    }
    AImage_delete(image);
    GetPreviewTelemetry().OnImageReleased();
}

void onBufferRemoved(void *context, AImageReader *reader, AHardwareBuffer *buf) {
    (void) context;
    (void) reader;
    (void) buf;
    GetPreviewTelemetry().OnBufferRemovedEvent();
}

}  // namespace

struct NativeCapturer {
    AImageReader *reader = nullptr;
    ANativeWindow *window = nullptr;
    AImageReader_ImageListener listener{};
    AImageReader_BufferRemovedListener bufferRemovedListener{};
    bool bufferRemovedRegistered = false;
    int width = 0;
    int height = 0;
    // 归属到单次 NativeCapturer 实例，超时隔离旧采集器后新实例不再受残留回调计数干扰
    std::atomic<bool> closing{false};
    std::atomic<int> callbacks_in_flight{0};
};

static std::mutex g_capturer_mutex;
static NativeCapturer *g_capturer = nullptr;

static void ReleaseNativeCapturerLocked();

enum ReleaseStage : int {
    RELEASE_IDLE = 0,
    RELEASE_DETACH_LISTENER,
    RELEASE_WAIT_CALLBACK,
    RELEASE_DRAIN_PREVIEW,
    RELEASE_DELETE_READER,
    RELEASE_BLANK_PREVIEW,
    RELEASE_FRAME_BUFFERS,
};

static constexpr const char *kReleaseStageNames[] = {
        "idle", "detach_listener", "wait_callback", "drain_preview", "delete_reader", "blank_preview",
        "frame_buffers",
};

static std::atomic<int> g_release_stage{RELEASE_IDLE};
static std::atomic<int64_t> g_release_stage_since_ms{0};
static std::atomic<uint64_t> g_capture_run_id{0};

static constexpr int kCallbackDrainTimeoutMs = 500;
static constexpr int kPreviewDrainTimeoutMs = 500;

static bool WaitForCapturerCallbacks(NativeCapturer *capturer, int timeoutMs) {
    if (!capturer) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (capturer->callbacks_in_flight.load(std::memory_order_seq_cst) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

static int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static void EnterReleaseStage(ReleaseStage stage) {
    g_release_stage_since_ms.store(NowMs(), std::memory_order_relaxed);
    g_release_stage.store(stage, std::memory_order_release);
}

static void ConsumeLatestImage(AImageReader *reader) {
    auto &telemetry = GetPreviewTelemetry();
    const bool telemetryOn = telemetry.IsEnabled();
    if (telemetryOn) {
        telemetry.OnCaptureCallback();
    }

    AImage *image = nullptr;
    if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || !image) {
        if (telemetryOn) {
            telemetry.OnCaptureAcquireFailed(DropReason::kAcquireFailed);
        }
        return;
    }

    const int32_t heldAtAcquire = telemetry.OnImageAcquired();
    if (telemetryOn) {
        telemetry.OnCaptureAcquireSuccess();
    }

    PreviewFrameRecord record{};
    record.id.run_id = g_capture_run_id.load(std::memory_order_acquire);
    record.id.display_generation = GetCaptureDisplayGeneration();
    record.frame_type = TelemetryFrameType::kReal;

    const bool pacingOn = IsPreviewPacingDebugEnabled();
    if (telemetryOn || pacingOn) {
        record.acquire_monotonic_ns = PreviewTelemetryCollector::MonotonicNowNs();
        int64_t sourceTsNs = kUnknownInt64;
        if (AImage_getTimestamp(image, &sourceTsNs) == AMEDIA_OK && sourceTsNs > 0) {
            record.source_timestamp_ns = sourceTsNs;
        }
    }
    if (telemetryOn) {
        record.held_images_at_acquire = heldAtAcquire;
        const auto &mediaApi = GetOptionalMediaApi();
        if (mediaApi.getDataSpace) {
            int32_t dataspace = 0;
            if (mediaApi.getDataSpace(image, &dataspace) == AMEDIA_OK) {
                record.color_dataspace = dataspace;
            }
        }
    }

    AHardwareBuffer *hb = nullptr;
    if (AImage_getHardwareBuffer(image, &hb) == AMEDIA_OK && hb) {
        const bool bgrActiveBefore = IsBgrConsumerActive();
        const bool bgrHandled = OnCapturedHardwareBuffer(hb);
        if (telemetryOn) {
            if (bgrHandled && bgrActiveBefore) {
                record.bgr_publish_monotonic_ns = PreviewTelemetryCollector::MonotonicNowNs();
                telemetry.OnBgrPublished(false);
                record.extra_hw_buffer_refs = 0;
            } else {
                // Deferred BGR ownership lives inside read-only bridge_frame_buffer; keep unknown rather than fabricating.
                record.extra_hw_buffer_refs = kUnknownInt32;
            }
        }
    } else if (telemetryOn) {
        telemetry.OnCaptureAcquireFailed(DropReason::kNoHardwareBuffer);
    }

    record.id.capture_seq = GetFrameCount();

    bool handedOver = false;
    if (IsPreviewEnabled()) {
        handedOver = DispatchPreview(image, record);
    }

    if (!handedOver) {
        if (telemetryOn) {
            record.drop_reason = DropReason::kPreviewDisabled;
            telemetry.RecordFrame(record);
        }
        ReleaseCapturedImage(image);
    }
}

static void onImageAvailable(void *context, AImageReader *reader) {
    auto *capturer = static_cast<NativeCapturer *>(context);
    if (!capturer) {
        return;
    }
    // seq_cst 与 ReleaseNativeCapturer 的 closing=true / 读回调计数构成 Dekker 同步，防止收尾竞态
    capturer->callbacks_in_flight.fetch_add(1, std::memory_order_seq_cst);
    if (!capturer->closing.load(std::memory_order_seq_cst)) {
        ConsumeLatestImage(reader);
    } else {
        GetPreviewTelemetry().OnLateCallback();
    }
    capturer->callbacks_in_flight.fetch_sub(1, std::memory_order_seq_cst);
}

void SetCaptureDisplayGeneration(int64_t generation) {
    SetFrameBufferDisplayGeneration(generation);
    NotifyPreviewDisplayGenerationChanged(generation);
}

int64_t GetCaptureDisplayGeneration() {
    return GetFrameBufferDisplayGeneration();
}

jobject SetupNativeCapturer(JNIEnv *env, int width, int height) {
    std::lock_guard<std::mutex> lock(g_capturer_mutex);
    ReleaseNativeCapturerLocked();
    if (!IsValidFrameDimensions(width, height)) {
        LOGE("SetupNativeCapturer: invalid dimensions %dx%d", width, height);
        return nullptr;
    }
    InitFrameBuffers(width, height);

    g_capturer = new NativeCapturer();
    g_capturer->width = width;
    g_capturer->height = height;

    media_status_t status = AImageReader_newWithUsage(
            width, height, AIMAGE_FORMAT_RGBA_8888,
            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 5,
            &g_capturer->reader);
    if (status != AMEDIA_OK) {
        LOGE("AImageReader_newWithUsage failed: %d", status);
        delete g_capturer;
        g_capturer = nullptr;
        ReleaseFrameBuffers();
        return nullptr;
    }

    const uint64_t nextRunId = g_capture_run_id.fetch_add(1, std::memory_order_acq_rel) + 1;
    GetPreviewTelemetry().SetResolution(width, height);
    SetPreviewRunId(nextRunId);

    g_capturer->closing.store(false, std::memory_order_seq_cst);
    g_capturer->listener.context = g_capturer;
    g_capturer->listener.onImageAvailable = onImageAvailable;
    status = AImageReader_setImageListener(g_capturer->reader, &g_capturer->listener);
    if (status != AMEDIA_OK) {
        LOGE("SetupNativeCapturer: AImageReader_setImageListener failed: %d", status);
        AImageReader_delete(g_capturer->reader);
        delete g_capturer;
        g_capturer = nullptr;
        ReleaseFrameBuffers();
        return nullptr;
    }

    const auto &mediaApi = GetOptionalMediaApi();
    if (mediaApi.setBufferRemovedListener) {
        g_capturer->bufferRemovedListener.context = g_capturer;
        g_capturer->bufferRemovedListener.onBufferRemoved = onBufferRemoved;
        if (mediaApi.setBufferRemovedListener(g_capturer->reader, &g_capturer->bufferRemovedListener) == AMEDIA_OK) {
            g_capturer->bufferRemovedRegistered = true;
        }
    }

    status = AImageReader_getWindow(g_capturer->reader, &g_capturer->window);
    if (status != AMEDIA_OK || !g_capturer->window) {
        LOGE("SetupNativeCapturer: AImageReader_getWindow failed: status=%d, window=%p",
             status, g_capturer->window);
        g_capturer->closing.store(true, std::memory_order_seq_cst);
        if (g_capturer->bufferRemovedRegistered && mediaApi.setBufferRemovedListener) {
            mediaApi.setBufferRemovedListener(g_capturer->reader, nullptr);
            g_capturer->bufferRemovedRegistered = false;
        }
        AImageReader_setImageListener(g_capturer->reader, nullptr);
        if (WaitForCapturerCallbacks(g_capturer, kCallbackDrainTimeoutMs)) {
            AImageReader_delete(g_capturer->reader);
            delete g_capturer;
        } else {
            LOGE("SetupNativeCapturer: callback still in flight after %dms on rollback, isolating capturer",
                 kCallbackDrainTimeoutMs);
        }
        g_capturer = nullptr;
        ReleaseFrameBuffers();
        return nullptr;
    }

    return ANativeWindow_toSurface(env, g_capturer->window);
}

void ReleaseNativeCapturer() {
    std::lock_guard<std::mutex> lock(g_capturer_mutex);
    ReleaseNativeCapturerLocked();
}

static void ReleaseNativeCapturerLocked() {
    bool callbacksIdle = true;
    if (g_capturer && g_capturer->reader) {
        g_capturer->closing.store(true, std::memory_order_seq_cst);
        EnterReleaseStage(RELEASE_DETACH_LISTENER);
        const auto &mediaApi = GetOptionalMediaApi();
        if (g_capturer->bufferRemovedRegistered && mediaApi.setBufferRemovedListener) {
            mediaApi.setBufferRemovedListener(g_capturer->reader, nullptr);
            g_capturer->bufferRemovedRegistered = false;
        }
        AImageReader_setImageListener(g_capturer->reader, nullptr);
        EnterReleaseStage(RELEASE_WAIT_CALLBACK);
        callbacksIdle = WaitForCapturerCallbacks(g_capturer, kCallbackDrainTimeoutMs);
        if (!callbacksIdle) {
            LOGE("ReleaseNativeCapturer: image callback still in flight after %dms, isolating capturer",
                 kCallbackDrainTimeoutMs);
        }
    }

    ClearDeferredHardwareBuffer();
    EnterReleaseStage(RELEASE_DRAIN_PREVIEW);
    const bool previewIdle = DrainPreviewQueue(kPreviewDrainTimeoutMs);
    if (!previewIdle) {
        GetPreviewTelemetry().OnDrainTimeout();
    }

    if (g_capturer) {
        if (g_capturer->reader && previewIdle && callbacksIdle) {
            EnterReleaseStage(RELEASE_DELETE_READER);
            AImageReader_delete(g_capturer->reader);
        } else if (g_capturer->reader) {
            LOGE("ReleaseNativeCapturer: reader still busy (callbacksIdle=%d previewIdle=%d), leaking reader to avoid UAF",
                 callbacksIdle ? 1 : 0, previewIdle ? 1 : 0);
        }

        if (callbacksIdle) {
            delete g_capturer;
        } else {
            // 回调仍可能访问 context，隔离旧对象防止 UAF；下次 Setup 将创建独立 NativeCapturer
            LOGE("ReleaseNativeCapturer: isolating NativeCapturer while callback is still in flight");
        }
        g_capturer = nullptr;
        LOGI("NativeCapturer released");
    }

    EnterReleaseStage(RELEASE_BLANK_PREVIEW);
    BlankPreview(GetFrameCount());
    EnterReleaseStage(RELEASE_FRAME_BUFFERS);
    SetCaptureDisplayGeneration(0);
    ReleaseFrameBuffers();
    EnterReleaseStage(RELEASE_IDLE);
}

std::string DescribeReleaseStage() {
    const int stage = g_release_stage.load(std::memory_order_acquire);
    const std::string buffers = DescribeFrameBufferRelease();
    if (stage == RELEASE_IDLE) {
        return buffers.empty() ? std::string() : "frame_buffers " + buffers;
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "%s for %lldms", kReleaseStageNames[stage],
             static_cast<long long>(NowMs() - g_release_stage_since_ms.load(std::memory_order_relaxed)));
    std::string out(buf);
    if (!buffers.empty()) {
        out += " ";
        out += buffers;
    }
    return out;
}
