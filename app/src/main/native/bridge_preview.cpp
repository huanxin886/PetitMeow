#include "bridge_preview.h"

#include "bridge_frame_buffer.h"
#include "bridge_preview_memc.h"
#include "preview_history_pool.h"
#include "preview_interpolator.h"
#include "preview_pacer.h"
#include "preview_telemetry.h"

#include <android/hardware_buffer.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <media/NdkImageReader.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>

#ifndef EGL_TIMESTAMPS_ANDROID
#define EGL_TIMESTAMPS_ANDROID 0x3430
#endif
#ifndef EGL_DISPLAY_PRESENT_TIME_ANDROID
#define EGL_DISPLAY_PRESENT_TIME_ANDROID 0x3434
#endif
#ifndef EGL_TIMESTAMP_PENDING_ANDROID
#define EGL_TIMESTAMP_PENDING_ANDROID (-2)
#endif
#ifndef EGL_TIMESTAMP_INVALID_ANDROID
#define EGL_TIMESTAMP_INVALID_ANDROID (-1)
#endif
#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_QUERY_RESULT_EXT
#define GL_QUERY_RESULT_EXT 0x8866
#endif
#ifndef GL_QUERY_RESULT_AVAILABLE_EXT
#define GL_QUERY_RESULT_AVAILABLE_EXT 0x8867
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif
#ifndef EGL_OPENGL_ES3_BIT_KHR
#define EGL_OPENGL_ES3_BIT_KHR 0x0040
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_NO_NATIVE_FENCE_FD_ANDROID
#define EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)
#endif

namespace {

using namespace petit::preview;

using GetNextFrameIdAndroidFn = EGLBoolean(EGLAPIENTRY *)(EGLDisplay, EGLSurface, EGLuint64KHR *);
using GetFrameTimestampsAndroidFn = EGLBoolean(EGLAPIENTRY *)(
        EGLDisplay, EGLSurface, EGLuint64KHR, EGLint, const EGLint *, EGLnsecsANDROID *);
using GlGenQueriesExtFn = void(GL_APIENTRY *)(GLsizei, GLuint *);
using GlDeleteQueriesExtFn = void(GL_APIENTRY *)(GLsizei, const GLuint *);
using GlBeginQueryExtFn = void(GL_APIENTRY *)(GLenum, GLuint);
using GlEndQueryExtFn = void(GL_APIENTRY *)(GLenum);
using GlGetQueryObjectivExtFn = void(GL_APIENTRY *)(GLuint, GLenum, GLint *);
using GlGetQueryObjectui64vExtFn = void(GL_APIENTRY *)(GLuint, GLenum, GLuint64 *);
using AImageDeleteAsyncFn = void (*)(AImage *, int);

PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC g_eglGetNativeClientBufferANDROID = nullptr;
PFNEGLCREATEIMAGEKHRPROC g_eglCreateImageKHR = nullptr;
PFNEGLDESTROYIMAGEKHRPROC g_eglDestroyImageKHR = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC g_glEGLImageTargetTexture2DOES = nullptr;
PFNEGLCREATESYNCKHRPROC g_eglCreateSyncKHR = nullptr;
PFNEGLDESTROYSYNCKHRPROC g_eglDestroySyncKHR = nullptr;
PFNEGLDUPNATIVEFENCEFDANDROIDPROC g_eglDupNativeFenceFDANDROID = nullptr;
AImageDeleteAsyncFn g_aImageDeleteAsync = nullptr;
GetNextFrameIdAndroidFn g_eglGetNextFrameIdANDROID = nullptr;
GetFrameTimestampsAndroidFn g_eglGetFrameTimestampsANDROID = nullptr;
GlGenQueriesExtFn g_glGenQueriesEXT = nullptr;
GlDeleteQueriesExtFn g_glDeleteQueriesEXT = nullptr;
GlBeginQueryExtFn g_glBeginQueryEXT = nullptr;
GlEndQueryExtFn g_glEndQueryEXT = nullptr;
GlGetQueryObjectivExtFn g_glGetQueryObjectivEXT = nullptr;
GlGetQueryObjectui64vExtFn g_glGetQueryObjectui64vEXT = nullptr;

struct EGLState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLint surfaceWidth = 0;
    EGLint surfaceHeight = 0;
    bool gles3Config = false;
    bool gles3Active = false;
    bool oesExternalEssl3Supported = false;
    bool colorBufferFloatSupported = false;
    bool nativeFenceSupported = false;
    GLuint program = 0;
    GLuint blit2dProgram = 0;
    GLuint textureId = 0;
    GLuint historyTex[2] = {0, 0};
    GLuint historyFbo[2] = {0, 0};
    int32_t historyWidth = 0;
    int32_t historyHeight = 0;
    DualHistoryPoolState historyPool;
    PreviewMemcPipeline memcPipeline;
    bool timestampsSupported = false;
    bool gpuTimerSupported = false;
    GLuint gpuTimerQueries[2] = {0, 0};
    bool gpuTimerInFlight[2] = {false, false};
    int gpuTimerCursor = 0;
    int64_t lastGpuTimeNs = kUnknownInt64;
    uint64_t gpuTimerDisjointCount = 0;
    bool glInitFailed = false;
};

struct QueuedPreviewItem {
    AImage *image = nullptr;
    PreviewFrameRecord record{};
    bool hasRecord = false;
};

struct RenderResult {
    bool submitted = false;
    DropReason dropReason = DropReason::kNone;
    int32_t eglError = 0;
    int64_t swapStartNs = kUnknownInt64;
    int64_t swapEndNs = kUnknownInt64;
    int64_t actualPresentNs = kUnknownInt64;
};

const char *VERTEX_SHADER = R"(
attribute vec4 vPosition;
attribute vec2 vTexCoord;
varying vec2 fTexCoord;
void main() {
    gl_Position = vPosition;
    fTexCoord = vTexCoord;
}
)";

const char *FRAGMENT_SHADER = R"(
#extension GL_OES_EGL_image_external : require
precision mediump float;
uniform samplerExternalOES sTexture;
varying vec2 fTexCoord;
void main() {
    gl_FragColor = texture2D(sTexture, fTexCoord);
}
)";

const char *FRAGMENT_SHADER_2D_BLIT = R"(
precision highp float;
uniform sampler2D sTexture;
varying vec2 fTexCoord;
void main() {
    gl_FragColor = texture2D(sTexture, fTexCoord);
}
)";

jobject g_previewSurfaceObj = nullptr;
std::mutex g_previewMutex;
std::atomic<bool> g_hasPreview{false};

// Session / epoch tracking (all enhanced features default strictly OFF).
std::atomic<uint64_t> g_runId{0};
std::atomic<int64_t> g_displayGeneration{0};
std::atomic<uint64_t> g_surfaceEpoch{0};
std::atomic<uint64_t> g_modeEpoch{1};
std::atomic<int32_t> g_requestedMode{static_cast<int32_t>(PreviewMode::kPassthroughOff)};
std::atomic<int32_t> g_effectiveMode{static_cast<int32_t>(PreviewMode::kPassthroughOff)};
std::atomic<int32_t> g_effectiveReason{static_cast<int32_t>(ActiveModeReason::kDefaultOff)};
std::atomic<bool> g_touchActive{false};
std::atomic<bool> g_guardThermalThrottle{false};
std::atomic<bool> g_guardThermalCritical{false};
std::atomic<bool> g_guardPipOrHidden{false};
std::atomic<bool> g_guardStaleBlocked{false};
std::atomic<int32_t> g_displayRefreshMilliHz{0};
std::atomic<bool> g_sourceDomainCalibrated{false};
std::atomic<bool> g_gpuTimerSupportedAtomic{false};
std::atomic<bool> g_gles3ActiveAtomic{false};
std::atomic<bool> g_nativeFenceSupportedAtomic{false};
std::atomic<bool> g_colorBufferFloatAtomic{false};
std::atomic<bool> g_historyPoolAllocatedAtomic{false};
std::atomic<bool> g_vsyncWaitActive{false};
std::atomic<uint64_t> g_vsyncTickSeq{0};

EGLState g_eglState;
PendingPresentQueue g_pendingPresentQueue;
std::thread g_renderThread;
std::queue<QueuedPreviewItem> g_renderQueue;
std::mutex g_renderMutex;
std::condition_variable g_renderCv;
// Incremented under g_renderMutex on every enqueue, overwrite, control, touch, or config event
// so any interruptible pacing wait wakes immediately without relying on a future VSync tick.
uint64_t g_controlRevision = 0;
std::atomic<bool> g_renderThreadRunning{false};
ANativeWindow *g_pendingWindow = nullptr;
bool g_pendingDetach = false;
bool g_pendingBlank = false;
AImage *g_renderingImage = nullptr;
std::condition_variable g_renderDoneCv;

// Dynamic AChoreographer VSync monitor running on a dedicated ALooper thread.
// Only posts callbacks while enhanced mode is active; completely idle (0 wakeups) in OFF mode.
class PreviewVsyncMonitor {
public:
    using OpaqueChoreographer = void;
    using OpaqueFrameCallbackData = void;
    using FrameCallbackFn = void (*)(long frameTimeNanos, void *data);
    using FrameCallback64Fn = void (*)(int64_t frameTimeNanos, void *data);
    using VsyncCallbackFn = void (*)(const OpaqueFrameCallbackData *data, void *userData);
    using GetInstanceFn = OpaqueChoreographer *(*)();
    using PostFrameCallbackFn = void (*)(OpaqueChoreographer *, FrameCallbackFn, void *);
    using PostFrameCallback64Fn = void (*)(OpaqueChoreographer *, FrameCallback64Fn, void *);
    using PostVsyncCallbackFn = void (*)(OpaqueChoreographer *, VsyncCallbackFn, void *);
    using GetFrameTimeNanosFn = int64_t (*)(const OpaqueFrameCallbackData *);
    using GetPreferredTimelineFn = size_t (*)(const OpaqueFrameCallbackData *);
    using GetTimelinesLengthFn = size_t (*)(const OpaqueFrameCallbackData *);
    using GetExpectedPresentFn = int64_t (*)(const OpaqueFrameCallbackData *, size_t);

    void SetActive(bool active) {
        active_.store(active, std::memory_order_release);
        if (!active) {
            epoch_.fetch_add(1, std::memory_order_acq_rel);
            last_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
            next_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
            return;
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (!started_) {
            started_ = true;
            stop_requested_.store(false, std::memory_order_release);
            thread_ = std::thread(&PreviewVsyncMonitor::Loop, this);
        } else if (looper_) {
            ALooper_wake(looper_);
        }
    }

    void Shutdown() {
        active_.store(false, std::memory_order_release);
        epoch_.fetch_add(1, std::memory_order_acq_rel);
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_requested_.store(true, std::memory_order_release);
            if (looper_) {
                ALooper_wake(looper_);
            }
            if (thread_.joinable()) {
                toJoin = std::move(thread_);
            }
            started_ = false;
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
        last_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
        next_vsync_ns_.store(kUnknownInt64, std::memory_order_release);
    }

    bool IsAvailable() const {
        return available_.load(std::memory_order_acquire);
    }

    int64_t LastVsyncNs() const {
        return last_vsync_ns_.load(std::memory_order_acquire);
    }

    int64_t NextVsyncNs() const {
        return next_vsync_ns_.load(std::memory_order_acquire);
    }

private:
    void ResolveSymbolsOnce() {
        if (symbols_resolved_) {
            return;
        }
        symbols_resolved_ = true;
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            return;
        }
        get_instance_ = reinterpret_cast<GetInstanceFn>(dlsym(lib, "AChoreographer_getInstance"));
        post_vsync_ = reinterpret_cast<PostVsyncCallbackFn>(dlsym(lib, "AChoreographer_postVsyncCallback"));
        get_frame_time_ = reinterpret_cast<GetFrameTimeNanosFn>(
                dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimeNanos"));
        get_preferred_idx_ = reinterpret_cast<GetPreferredTimelineFn>(
                dlsym(lib, "AChoreographerFrameCallbackData_getPreferredFrameTimelineIndex"));
        get_timelines_len_ = reinterpret_cast<GetTimelinesLengthFn>(
                dlsym(lib, "AChoreographerFrameCallbackData_getFrameTimelinesLength"));
        get_expected_present_ = reinterpret_cast<GetExpectedPresentFn>(
                dlsym(lib, "AChoreographerFrameCallbackData_getExpectedPresentationTimeNanos"));
        post_cb64_ = reinterpret_cast<PostFrameCallback64Fn>(
                dlsym(lib, "AChoreographer_postFrameCallback64"));
        post_cb_ = reinterpret_cast<PostFrameCallbackFn>(
                dlsym(lib, "AChoreographer_postFrameCallback"));
    }

    void OnTick(int64_t frameTimeNs, int64_t expectedPresentNs) {
        callback_pending_.store(false, std::memory_order_release);
        if (!active_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        if (frameTimeNs > 0) {
            const int64_t prev = last_vsync_ns_.exchange(frameTimeNs, std::memory_order_acq_rel);
            int64_t nextNs = expectedPresentNs;
            if (nextNs <= frameTimeNs) {
                int64_t periodNs = 0;
                const int32_t milliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
                if (milliHz > 0) {
                    periodNs = static_cast<int64_t>(
                            std::llround(1000000000000.0 / static_cast<double>(milliHz)));
                } else if (prev > 0 && frameTimeNs > prev && (frameTimeNs - prev) < 100000000LL) {
                    periodNs = frameTimeNs - prev;
                }
                nextNs = (periodNs > 0) ? (frameTimeNs + periodNs) : kUnknownInt64;
            }
            next_vsync_ns_.store(nextNs, std::memory_order_release);
            g_vsyncTickSeq.fetch_add(1, std::memory_order_acq_rel);
            if (g_vsyncWaitActive.load(std::memory_order_acquire)) {
                g_renderCv.notify_one();
            }
        }
        ScheduleNextLocked();
    }

    static void StaticVsyncCb(const OpaqueFrameCallbackData *cbData, void *userData) {
        auto *self = static_cast<PreviewVsyncMonitor *>(userData);
        if (!self || !cbData) {
            return;
        }
        const int64_t frameTimeNs = self->get_frame_time_ ? self->get_frame_time_(cbData) : kUnknownInt64;
        int64_t expectedPresentNs = kUnknownInt64;
        if (self->get_timelines_len_ && self->get_preferred_idx_ && self->get_expected_present_) {
            const size_t len = self->get_timelines_len_(cbData);
            const size_t pref = self->get_preferred_idx_(cbData);
            if (len > 0 && pref < len) {
                expectedPresentNs = self->get_expected_present_(cbData, pref);
            }
        }
        self->OnTick(frameTimeNs, expectedPresentNs);
    }

    static void StaticCb64(int64_t frameTimeNanos, void *userData) {
        auto *self = static_cast<PreviewVsyncMonitor *>(userData);
        if (self) {
            self->OnTick(frameTimeNanos, kUnknownInt64);
        }
    }

    static void StaticCb32(long frameTimeNanos, void *userData) {
        auto *self = static_cast<PreviewVsyncMonitor *>(userData);
        if (self) {
            self->OnTick(static_cast<int64_t>(frameTimeNanos), kUnknownInt64);
        }
    }

    void ScheduleNextLocked() {
        if (!choreographer_ || !active_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        bool expected = false;
        if (!callback_pending_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }
        if (post_vsync_ && get_frame_time_) {
            post_vsync_(choreographer_, &PreviewVsyncMonitor::StaticVsyncCb, this);
        } else if (post_cb64_) {
            post_cb64_(choreographer_, &PreviewVsyncMonitor::StaticCb64, this);
        } else if (post_cb_) {
            post_cb_(choreographer_, &PreviewVsyncMonitor::StaticCb32, this);
        } else {
            callback_pending_.store(false, std::memory_order_release);
        }
    }

    void Loop() {
        ResolveSymbolsOnce();
        ALooper *looper = ALooper_prepare(0);
        if (looper) {
            ALooper_acquire(looper);
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            looper_ = looper;
        }
        if (get_instance_ && (post_vsync_ || post_cb64_ || post_cb_)) {
            choreographer_ = get_instance_();
        }
        const bool avail = (looper != nullptr && choreographer_ != nullptr);
        available_.store(avail, std::memory_order_release);
        if (!avail) {
            if (looper) {
                ALooper_release(looper);
                std::lock_guard<std::mutex> lock(mu_);
                looper_ = nullptr;
            }
            return;
        }

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (active_.load(std::memory_order_acquire)) {
                ScheduleNextLocked();
                ALooper_pollOnce(100, nullptr, nullptr, nullptr);
            } else {
                ALooper_pollOnce(250, nullptr, nullptr, nullptr);
            }
        }

        choreographer_ = nullptr;
        callback_pending_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mu_);
            looper_ = nullptr;
        }
        ALooper_release(looper);
    }

    std::mutex mu_;
    std::thread thread_;
    ALooper *looper_ = nullptr;
    OpaqueChoreographer *choreographer_ = nullptr;
    bool started_ = false;
    bool symbols_resolved_ = false;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> active_{false};
    std::atomic<bool> available_{false};
    std::atomic<bool> callback_pending_{false};
    std::atomic<uint64_t> epoch_{1};
    std::atomic<int64_t> last_vsync_ns_{kUnknownInt64};
    std::atomic<int64_t> next_vsync_ns_{kUnknownInt64};

    GetInstanceFn get_instance_ = nullptr;
    PostVsyncCallbackFn post_vsync_ = nullptr;
    GetFrameTimeNanosFn get_frame_time_ = nullptr;
    GetPreferredTimelineFn get_preferred_idx_ = nullptr;
    GetTimelinesLengthFn get_timelines_len_ = nullptr;
    GetExpectedPresentFn get_expected_present_ = nullptr;
    PostFrameCallback64Fn post_cb64_ = nullptr;
    PostFrameCallbackFn post_cb_ = nullptr;
};

PreviewVsyncMonitor g_vsyncMonitor;

bool HasExtension(const char *extensions, const char *target) {
    if (!extensions || !target) {
        return false;
    }
    const size_t targetLen = std::strlen(target);
    const char *cursor = extensions;
    while ((cursor = std::strstr(cursor, target)) != nullptr) {
        const bool startOk = (cursor == extensions) || (cursor[-1] == ' ');
        const char endChar = cursor[targetLen];
        const bool endOk = (endChar == '\0') || (endChar == ' ');
        if (startOk && endOk) {
            return true;
        }
        cursor += targetLen;
    }
    return false;
}

void ReleasePreviewImage(AImage *image) {
    if (!image) {
        return;
    }
    AImage_delete(image);
    GetPreviewTelemetry().OnImageReleased();
}

void ReleasePreviewImageAsync(AImage *image, int fenceFd, bool hadFboCopy) {
    if (!image) {
        if (fenceFd >= 0) {
            close(fenceFd);
        }
        return;
    }
    const FenceReleaseAction action = DecideFenceReleaseAction(
            g_eglState.nativeFenceSupported,
            g_aImageDeleteAsync != nullptr,
            fenceFd);
    if (action == FenceReleaseAction::kDeleteAsyncWithFence) {
        g_aImageDeleteAsync(image, fenceFd);
        GetPreviewTelemetry().OnImageReleased();
        return;
    }
    if (action == FenceReleaseAction::kCloseFenceAndSyncDelete && fenceFd >= 0) {
        close(fenceFd);
    }
    if (hadFboCopy) {
        glFinish();
    }
    ReleasePreviewImage(image);
}

FrameIdentity CurrentActiveEpoch() {
    FrameIdentity epoch{};
    epoch.run_id = g_runId.load(std::memory_order_acquire);
    epoch.display_generation = g_displayGeneration.load(std::memory_order_acquire);
    epoch.surface_epoch = g_surfaceEpoch.load(std::memory_order_acquire);
    epoch.capture_seq = kUnknownInt64;
    epoch.mode_epoch = g_modeEpoch.load(std::memory_order_acquire);
    return epoch;
}

PreviewMode CurrentRequestedMode() {
    return PreviewModeFromInt(g_requestedMode.load(std::memory_order_acquire));
}

PreviewGuardState CurrentGuardState() {
    PreviewGuardState g{};
    g.thermal_throttle = g_guardThermalThrottle.load(std::memory_order_acquire);
    g.thermal_critical = g_guardThermalCritical.load(std::memory_order_acquire);
    g.pip_or_hidden = g_guardPipOrHidden.load(std::memory_order_acquire);
    g.stale_guard_blocked = g_guardStaleBlocked.load(std::memory_order_acquire);
    return g;
}

PacerConfig BuildCurrentPacerConfig() {
    PacerConfig cfg{};
    const auto resolved = ResolveGuardedPreviewMode(
            CurrentRequestedMode(),
            g_hasPreview.load(std::memory_order_acquire),
            g_touchActive.load(std::memory_order_acquire),
            CurrentGuardState(),
            g_displayRefreshMilliHz.load(std::memory_order_acquire),
            g_gles3ActiveAtomic.load(std::memory_order_acquire));
    cfg.enabled = (resolved.effective_mode != PreviewMode::kPassthroughOff);
    const int32_t milliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
    cfg.display_refresh_hz = (milliHz > 0) ? (static_cast<double>(milliHz) / 1000.0) : 0.0;
    cfg.display_period_ns = kUnknownInt64;
    return cfg;
}

void SyncTelemetryStateLocked(bool surfaceAttached,
                              PreviewMode effectiveMode,
                              ActiveModeReason effectiveReason) {
    auto &telemetry = GetPreviewTelemetry();
    const uint64_t modeEpoch = g_modeEpoch.load(std::memory_order_acquire);
    telemetry.SetIdentityEpochs(
            g_runId.load(std::memory_order_acquire),
            g_displayGeneration.load(std::memory_order_acquire),
            g_surfaceEpoch.load(std::memory_order_acquire),
            modeEpoch);

    const PreviewMode requested = CurrentRequestedMode();
    if (!surfaceAttached) {
        g_effectiveMode.store(static_cast<int32_t>(PreviewMode::kPassthroughOff), std::memory_order_release);
        g_effectiveReason.store(static_cast<int32_t>(ActiveModeReason::kSurfaceDetached), std::memory_order_release);
        telemetry.SetModeState(requested, PreviewMode::kPassthroughOff,
                               ActiveModeReason::kSurfaceDetached, modeEpoch);
        return;
    }
    g_effectiveMode.store(static_cast<int32_t>(effectiveMode), std::memory_order_release);
    g_effectiveReason.store(static_cast<int32_t>(effectiveReason), std::memory_order_release);
    telemetry.SetModeState(requested, effectiveMode, effectiveReason, modeEpoch);
}

void SyncTelemetryDefaultLocked(bool surfaceAttached) {
    const auto resolved = ResolveGuardedPreviewMode(
            CurrentRequestedMode(),
            surfaceAttached,
            g_touchActive.load(std::memory_order_acquire),
            CurrentGuardState(),
            g_displayRefreshMilliHz.load(std::memory_order_acquire),
            g_gles3ActiveAtomic.load(std::memory_order_acquire));
    SyncTelemetryStateLocked(surfaceAttached, resolved.effective_mode, resolved.effective_reason);
}

void FlushPendingTimestampsAsUnknown() {
    g_pendingPresentQueue.FlushAsUnknown(GetPreviewTelemetry());
}

void PollPendingTimestamps() {
    auto &telemetry = GetPreviewTelemetry();
    if (!g_eglState.timestampsSupported || g_eglState.surface == EGL_NO_SURFACE ||
        !g_eglGetFrameTimestampsANDROID) {
        g_pendingPresentQueue.FlushAsUnknown(telemetry);
        return;
    }
    const EGLint queryAttr = EGL_DISPLAY_PRESENT_TIME_ANDROID;
    g_pendingPresentQueue.Poll(
            telemetry,
            [&](uint64_t frameId, int64_t &outPresentNs) -> PendingPresentQueue::QueryStatus {
                EGLnsecsANDROID presentNs = EGL_TIMESTAMP_INVALID_ANDROID;
                const EGLBoolean ok = g_eglGetFrameTimestampsANDROID(
                        g_eglState.display, g_eglState.surface,
                        static_cast<EGLuint64KHR>(frameId), 1, &queryAttr, &presentNs);
                if (ok == EGL_TRUE && presentNs > 0) {
                    outPresentNs = static_cast<int64_t>(presentNs);
                    return PendingPresentQueue::QueryStatus::kReady;
                }
                if (ok == EGL_TRUE && presentNs == EGL_TIMESTAMP_PENDING_ANDROID) {
                    return PendingPresentQueue::QueryStatus::kPending;
                }
                return PendingPresentQueue::QueryStatus::kUnavailable;
            });
}

void EnqueuePendingTimestamp(EGLuint64KHR frameId,
                             uint64_t sessionEpoch,
                             const PreviewFrameRecord &record) {
    g_pendingPresentQueue.Enqueue(
            static_cast<uint64_t>(frameId), sessionEpoch, record, GetPreviewTelemetry());
}

GLuint LoadShader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        LOGE("LoadShader: glCreateShader(0x%x) failed", type);
        GetPreviewTelemetry().OnEglError();
        return 0;
    }
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        char infoLog[256] = {};
        glGetShaderInfoLog(shader, sizeof(infoLog), nullptr, infoLog);
        LOGE("LoadShader: compile failed (type=0x%x): %s", type, infoLog);
        glDeleteShader(shader);
        GetPreviewTelemetry().OnEglError();
        return 0;
    }
    return shader;
}

void DrainPreviewQueueLocked(DropReason reason) {
    auto &telemetry = GetPreviewTelemetry();
    const bool telemetryOn = telemetry.IsEnabled();
    while (!g_renderQueue.empty()) {
        QueuedPreviewItem item = g_renderQueue.front();
        g_renderQueue.pop();
        if (telemetryOn && item.hasRecord) {
            item.record.drop_reason = reason;
            telemetry.OnPreviewDropped(reason);
            telemetry.RecordFrame(item.record);
        }
        ReleasePreviewImage(item.image);
    }
}

bool EnsureEglDisplay() {
    if (g_eglState.display != EGL_NO_DISPLAY) {
        return true;
    }

    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display == EGL_NO_DISPLAY || eglInitialize(display, nullptr, nullptr) == EGL_FALSE) {
        LOGE("EnsureEglDisplay: eglInitialize failed, error=0x%x", eglGetError());
        GetPreviewTelemetry().OnEglError();
        return false;
    }

    const EGLint configAttribsEs3[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_BLUE_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_RED_SIZE, 8,
            EGL_NONE
    };
    const EGLint configAttribsEs2[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_BLUE_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_RED_SIZE, 8,
            EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint numConfigs = 0;
    bool es3Config = false;
    if (eglChooseConfig(display, configAttribsEs3, &config, 1, &numConfigs) == EGL_TRUE &&
        numConfigs > 0) {
        es3Config = true;
    } else if (eglChooseConfig(display, configAttribsEs2, &config, 1, &numConfigs) == EGL_FALSE ||
               numConfigs <= 0) {
        LOGE("EnsureEglDisplay: eglChooseConfig failed, error=0x%x", eglGetError());
        GetPreviewTelemetry().OnEglError();
        return false;
    }

    const char *extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (HasExtension(extensions, "EGL_ANDROID_get_frame_timestamps")) {
        g_eglGetNextFrameIdANDROID = reinterpret_cast<GetNextFrameIdAndroidFn>(
                eglGetProcAddress("eglGetNextFrameIdANDROID"));
        g_eglGetFrameTimestampsANDROID = reinterpret_cast<GetFrameTimestampsAndroidFn>(
                eglGetProcAddress("eglGetFrameTimestampsANDROID"));
    }

    bool nativeFenceReady = false;
    if (HasExtension(extensions, "EGL_KHR_fence_sync") &&
        HasExtension(extensions, "EGL_ANDROID_native_fence_sync")) {
        g_eglCreateSyncKHR = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
                eglGetProcAddress("eglCreateSyncKHR"));
        g_eglDestroySyncKHR = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
                eglGetProcAddress("eglDestroySyncKHR"));
        g_eglDupNativeFenceFDANDROID = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
                eglGetProcAddress("eglDupNativeFenceFDANDROID"));
        nativeFenceReady = (g_eglCreateSyncKHR != nullptr &&
                            g_eglDestroySyncKHR != nullptr &&
                            g_eglDupNativeFenceFDANDROID != nullptr);
    }
    if (!g_aImageDeleteAsync) {
        void *mediaLib = dlopen("libmediandk.so", RTLD_NOW | RTLD_LOCAL);
        if (mediaLib) {
            g_aImageDeleteAsync = reinterpret_cast<AImageDeleteAsyncFn>(
                    dlsym(mediaLib, "AImage_deleteAsync"));
        }
    }

    g_eglState.display = display;
    g_eglState.config = config;
    g_eglState.gles3Config = es3Config;
    g_eglState.nativeFenceSupported = nativeFenceReady && (g_aImageDeleteAsync != nullptr);
    g_nativeFenceSupportedAtomic.store(g_eglState.nativeFenceSupported, std::memory_order_release);
    return true;
}

GLuint BuildProgram(const char *vertexSrc, const char *fragmentSrc) {
    GLuint vShader = LoadShader(GL_VERTEX_SHADER, vertexSrc);
    GLuint fShader = LoadShader(GL_FRAGMENT_SHADER, fragmentSrc);
    if (vShader == 0 || fShader == 0) {
        if (vShader != 0) glDeleteShader(vShader);
        if (fShader != 0) glDeleteShader(fShader);
        return 0;
    }

    GLuint program = glCreateProgram();
    if (program == 0) {
        glDeleteShader(vShader);
        glDeleteShader(fShader);
        GetPreviewTelemetry().OnEglError();
        return 0;
    }
    glAttachShader(program, vShader);
    glAttachShader(program, fShader);
    glLinkProgram(program);
    glDeleteShader(vShader);
    glDeleteShader(fShader);

    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char infoLog[256] = {};
        glGetProgramInfoLog(program, sizeof(infoLog), nullptr, infoLog);
        LOGE("BuildProgram: link failed: %s", infoLog);
        glDeleteProgram(program);
        GetPreviewTelemetry().OnEglError();
        return 0;
    }
    return program;
}

void ReleaseHistoryFbos() {
    g_eglState.memcPipeline.Release();
    if (g_eglState.historyFbo[0] != 0 || g_eglState.historyFbo[1] != 0) {
        glDeleteFramebuffers(2, g_eglState.historyFbo);
        g_eglState.historyFbo[0] = 0;
        g_eglState.historyFbo[1] = 0;
    }
    if (g_eglState.historyTex[0] != 0 || g_eglState.historyTex[1] != 0) {
        glDeleteTextures(2, g_eglState.historyTex);
        g_eglState.historyTex[0] = 0;
        g_eglState.historyTex[1] = 0;
    }
    g_eglState.historyWidth = 0;
    g_eglState.historyHeight = 0;
    g_eglState.historyPool.ReleaseResources();
    g_historyPoolAllocatedAtomic.store(false, std::memory_order_release);
}

bool EnsureHistoryFbos(int32_t width, int32_t height) {
    if (width <= 0 || height <= 0 || !g_eglState.gles3Active || g_eglState.blit2dProgram == 0) {
        return false;
    }
    if (g_eglState.historyFbo[0] != 0 && g_eglState.historyFbo[1] != 0 &&
        g_eglState.historyWidth == width && g_eglState.historyHeight == height) {
        return true;
    }

    ReleaseHistoryFbos();

    glGenTextures(2, g_eglState.historyTex);
    glGenFramebuffers(2, g_eglState.historyFbo);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, g_eglState.historyTex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glBindFramebuffer(GL_FRAMEBUFFER, g_eglState.historyFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, g_eglState.historyTex[i], 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            LOGE("EnsureHistoryFbos: slot %d incomplete (0x%x) for %dx%d",
                 i, status, width, height);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glBindTexture(GL_TEXTURE_2D, 0);
            ReleaseHistoryFbos();
            GetPreviewTelemetry().OnEglError();
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    g_eglState.historyWidth = width;
    g_eglState.historyHeight = height;
    g_historyPoolAllocatedAtomic.store(true, std::memory_order_release);
    return true;
}

bool EnsureGlObjects() {
    if (g_eglState.program != 0) {
        return true;
    }
    if (g_eglState.glInitFailed) {
        return false;
    }

    g_eglGetNativeClientBufferANDROID = reinterpret_cast<PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC>(
            eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    g_eglCreateImageKHR = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
            eglGetProcAddress("eglCreateImageKHR"));
    g_eglDestroyImageKHR = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
            eglGetProcAddress("eglDestroyImageKHR"));
    g_glEGLImageTargetTexture2DOES = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
            eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!g_eglGetNativeClientBufferANDROID || !g_eglCreateImageKHR ||
        !g_eglDestroyImageKHR || !g_glEGLImageTargetTexture2DOES) {
        LOGE("EnsureGlObjects: required EGL/OES extension proc missing");
        g_eglState.glInitFailed = true;
        GetPreviewTelemetry().OnEglError();
        return false;
    }

    GLuint program = BuildProgram(VERTEX_SHADER, FRAGMENT_SHADER);
    if (program == 0) {
        g_eglState.glInitFailed = true;
        return false;
    }
    glUseProgram(program);

    GLuint blit2dProgram = BuildProgram(VERTEX_SHADER, FRAGMENT_SHADER_2D_BLIT);

    GLuint textureId = 0;
    glGenTextures(1, &textureId);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, textureId);
    glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    g_eglState.program = program;
    g_eglState.blit2dProgram = blit2dProgram;
    g_eglState.textureId = textureId;

    // Probe GL extensions honestly; never fabricate GPU timer or float FBO support.
    const char *glExtensions = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
    g_eglState.oesExternalEssl3Supported =
            HasExtension(glExtensions, "GL_OES_EGL_image_external_essl3");
    g_eglState.colorBufferFloatSupported =
            HasExtension(glExtensions, "GL_EXT_color_buffer_float");
    g_colorBufferFloatAtomic.store(g_eglState.colorBufferFloatSupported, std::memory_order_release);
    bool gpuTimerReady = false;
    if (HasExtension(glExtensions, "GL_EXT_disjoint_timer_query")) {
        g_glGenQueriesEXT = reinterpret_cast<GlGenQueriesExtFn>(eglGetProcAddress("glGenQueriesEXT"));
        g_glDeleteQueriesEXT = reinterpret_cast<GlDeleteQueriesExtFn>(eglGetProcAddress("glDeleteQueriesEXT"));
        g_glBeginQueryEXT = reinterpret_cast<GlBeginQueryExtFn>(eglGetProcAddress("glBeginQueryEXT"));
        g_glEndQueryEXT = reinterpret_cast<GlEndQueryExtFn>(eglGetProcAddress("glEndQueryEXT"));
        g_glGetQueryObjectivEXT = reinterpret_cast<GlGetQueryObjectivExtFn>(
                eglGetProcAddress("glGetQueryObjectivEXT"));
        g_glGetQueryObjectui64vEXT = reinterpret_cast<GlGetQueryObjectui64vExtFn>(
                eglGetProcAddress("glGetQueryObjectui64vEXT"));
        if (g_glGenQueriesEXT && g_glDeleteQueriesEXT && g_glBeginQueryEXT &&
            g_glEndQueryEXT && g_glGetQueryObjectivEXT && g_glGetQueryObjectui64vEXT) {
            g_glGenQueriesEXT(2, g_eglState.gpuTimerQueries);
            gpuTimerReady = (g_eglState.gpuTimerQueries[0] != 0 && g_eglState.gpuTimerQueries[1] != 0);
        }
    }
    g_eglState.gpuTimerSupported = gpuTimerReady;
    g_gpuTimerSupportedAtomic.store(gpuTimerReady, std::memory_order_release);
    return true;
}

void DetachWindow() {
    FlushPendingTimestampsAsUnknown();
    g_eglState.timestampsSupported = false;
    g_eglState.gpuTimerInFlight[0] = false;
    g_eglState.gpuTimerInFlight[1] = false;
    g_sourceDomainCalibrated.store(false, std::memory_order_release);
    GetPreviewTelemetry().SetCapabilities(false, g_eglState.gpuTimerSupported, false);
    if (g_eglState.surface == EGL_NO_SURFACE) {
        return;
    }
    if (g_eglState.context != EGL_NO_CONTEXT &&
        eglMakeCurrent(g_eglState.display, g_eglState.surface, g_eglState.surface,
                       g_eglState.context) == EGL_TRUE) {
        ReleaseHistoryFbos();
    }
    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(g_eglState.display, g_eglState.surface);
    g_eglState.surface = EGL_NO_SURFACE;
    g_eglState.surfaceWidth = 0;
    g_eglState.surfaceHeight = 0;
}

bool AttachWindow(ANativeWindow *window) {
    if (!window || !EnsureEglDisplay()) {
        return false;
    }

    EGLSurface surface = eglCreateWindowSurface(g_eglState.display, g_eglState.config, window, nullptr);
    if (surface == EGL_NO_SURFACE) {
        LOGE("AttachWindow: eglCreateWindowSurface failed, error=0x%x", eglGetError());
        GetPreviewTelemetry().OnEglError();
        return false;
    }

    if (g_eglState.context == EGL_NO_CONTEXT) {
        bool createdEs3 = false;
        if (g_eglState.gles3Config) {
            const EGLint contextAttribsEs3[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
            g_eglState.context = eglCreateContext(
                    g_eglState.display, g_eglState.config, EGL_NO_CONTEXT, contextAttribsEs3);
            if (g_eglState.context != EGL_NO_CONTEXT) {
                createdEs3 = true;
            } else {
                LOGW("AttachWindow: GLES 3.0 context failed (0x%x), falling back to GLES 2.0",
                     eglGetError());
            }
        }
        if (g_eglState.context == EGL_NO_CONTEXT) {
            const EGLint contextAttribsEs2[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
            g_eglState.context = eglCreateContext(
                    g_eglState.display, g_eglState.config, EGL_NO_CONTEXT, contextAttribsEs2);
        }
        if (g_eglState.context == EGL_NO_CONTEXT) {
            LOGE("AttachWindow: eglCreateContext failed, error=0x%x", eglGetError());
            GetPreviewTelemetry().OnEglError();
            eglDestroySurface(g_eglState.display, surface);
            return false;
        }
        g_eglState.gles3Active = createdEs3;
    }

    if (eglMakeCurrent(g_eglState.display, surface, surface, g_eglState.context) == EGL_FALSE) {
        LOGE("AttachWindow: eglMakeCurrent failed, error=0x%x", eglGetError());
        GetPreviewTelemetry().OnEglError();
        eglDestroySurface(g_eglState.display, surface);
        return false;
    }

    EGLSurface previous = g_eglState.surface;
    g_eglState.surface = surface;
    if (previous != EGL_NO_SURFACE) {
        eglDestroySurface(g_eglState.display, previous);
    }

    if (g_eglState.display != EGL_NO_DISPLAY && g_eglState.surface != EGL_NO_SURFACE) {
        if (eglSwapInterval(g_eglState.display, 0) == EGL_FALSE) {
            LOGW("AttachWindow: eglSwapInterval(0) failed, error=0x%x", eglGetError());
        }
    }

    bool timestampsReady = false;
    if (g_eglGetNextFrameIdANDROID && g_eglGetFrameTimestampsANDROID) {
        if (eglSurfaceAttrib(g_eglState.display, surface, EGL_TIMESTAMPS_ANDROID, EGL_TRUE) == EGL_TRUE) {
            timestampsReady = true;
        }
    }
    g_eglState.timestampsSupported = timestampsReady;

    if (!EnsureGlObjects()) {
        g_gles3ActiveAtomic.store(false, std::memory_order_release);
        GetPreviewTelemetry().SetCapabilities(timestampsReady, false, false);
        eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return false;
    }
    const bool es3Ready = g_eglState.gles3Active && (g_eglState.blit2dProgram != 0);
    g_gles3ActiveAtomic.store(es3Ready, std::memory_order_release);
    GetPreviewTelemetry().SetCapabilities(
            timestampsReady,
            g_eglState.gpuTimerSupported,
            g_sourceDomainCalibrated.load(std::memory_order_acquire));

    EGLint width = 0;
    EGLint height = 0;
    eglQuerySurface(g_eglState.display, surface, EGL_WIDTH, &width);
    eglQuerySurface(g_eglState.display, surface, EGL_HEIGHT, &height);
    g_eglState.surfaceWidth = width;
    g_eglState.surfaceHeight = height;
    glViewport(0, 0, width, height);

    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return true;
}

void DestroyEgl() {
    FlushPendingTimestampsAsUnknown();
    if (g_eglState.display == EGL_NO_DISPLAY) {
        return;
    }
    if (g_eglState.surface != EGL_NO_SURFACE && g_eglState.context != EGL_NO_CONTEXT) {
        if (eglMakeCurrent(g_eglState.display, g_eglState.surface, g_eglState.surface,
                           g_eglState.context) == EGL_TRUE) {
            ReleaseHistoryFbos();
            if (g_eglState.gpuTimerSupported && g_glDeleteQueriesEXT) {
                g_glDeleteQueriesEXT(2, g_eglState.gpuTimerQueries);
            }
            if (g_eglState.blit2dProgram != 0) {
                glDeleteProgram(g_eglState.blit2dProgram);
                g_eglState.blit2dProgram = 0;
            }
            if (g_eglState.program != 0) {
                glDeleteProgram(g_eglState.program);
                g_eglState.program = 0;
            }
            if (g_eglState.textureId != 0) {
                glDeleteTextures(1, &g_eglState.textureId);
                g_eglState.textureId = 0;
            }
        }
    }
    g_gpuTimerSupportedAtomic.store(false, std::memory_order_release);
    g_gles3ActiveAtomic.store(false, std::memory_order_release);
    g_nativeFenceSupportedAtomic.store(false, std::memory_order_release);
    g_colorBufferFloatAtomic.store(false, std::memory_order_release);
    g_historyPoolAllocatedAtomic.store(false, std::memory_order_release);
    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_eglState.surface != EGL_NO_SURFACE) {
        eglDestroySurface(g_eglState.display, g_eglState.surface);
    }
    if (g_eglState.context != EGL_NO_CONTEXT) {
        eglDestroyContext(g_eglState.display, g_eglState.context);
    }
    eglTerminate(g_eglState.display);
    g_eglState = EGLState{};
}

bool MakeSurfaceCurrent(const char *caller, EGLint *outError = nullptr) {
    if (eglMakeCurrent(g_eglState.display, g_eglState.surface, g_eglState.surface,
                       g_eglState.context) == EGL_FALSE) {
        const EGLint err = eglGetError();
        if (outError) {
            *outError = err;
        }
        LOGE("%s: eglMakeCurrent failed, error=0x%x", caller, err);
        GetPreviewTelemetry().OnEglError();
        return false;
    }
    return true;
}

void ReleaseCurrent() {
    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void DrawTexturedQuad(GLuint program,
                      GLenum texTarget,
                      GLuint texId,
                      const GLfloat texCoords[8]) {
    static const GLfloat kVertices[8] = {-1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f, -1.0f};
    glUseProgram(program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(texTarget, texId);
    const GLint samplerLoc = glGetUniformLocation(program, "sTexture");
    if (samplerLoc >= 0) {
        glUniform1i(samplerLoc, 0);
    }
    const GLint posLoc = glGetAttribLocation(program, "vPosition");
    const GLint texLoc = glGetAttribLocation(program, "vTexCoord");
    glEnableVertexAttribArray(posLoc);
    glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, kVertices);
    glEnableVertexAttribArray(texLoc);
    glVertexAttribPointer(texLoc, 2, GL_FLOAT, GL_FALSE, 0, texCoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(posLoc);
    glDisableVertexAttribArray(texLoc);
}

RenderResult RenderPreview(AImage *rawImage,
                           AHardwareBuffer *hb,
                           bool useHistoryCopy,
                           const PreviewFrameRecord &record,
                           bool trackTelemetry,
                           EGLuint64KHR *outFrameId,
                           bool *outImageReleased) {
    RenderResult res{};
    if (outFrameId) {
        *outFrameId = 0;
    }
    if (outImageReleased) {
        *outImageReleased = false;
    }
    if (g_eglState.surface == EGL_NO_SURFACE || !g_eglState.program || !hb) {
        res.dropReason = DropReason::kEglSurfaceUnavailable;
        return res;
    }
    if (!g_eglGetNativeClientBufferANDROID || !g_eglCreateImageKHR ||
        !g_eglDestroyImageKHR || !g_glEGLImageTargetTexture2DOES) {
        res.dropReason = DropReason::kEglSurfaceUnavailable;
        return res;
    }

    EGLint makeCurrentErr = EGL_SUCCESS;
    if (!MakeSurfaceCurrent("RenderPreview", &makeCurrentErr)) {
        res.dropReason = DropReason::kEglSurfaceUnavailable;
        res.eglError = static_cast<int32_t>(makeCurrentErr);
        return res;
    }

    if (trackTelemetry && g_eglState.timestampsSupported) {
        PollPendingTimestamps();
    }

    if (!useHistoryCopy && g_eglState.historyPool.IsAllocated() &&
        CurrentRequestedMode() == PreviewMode::kPassthroughOff) {
        ReleaseHistoryFbos();
    }

    EGLClientBuffer clientBuffer = g_eglGetNativeClientBufferANDROID(hb);
    EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLImageKHR image = g_eglCreateImageKHR(g_eglState.display, EGL_NO_CONTEXT,
                                            EGL_NATIVE_BUFFER_ANDROID, clientBuffer, attrs);
    if (image == EGL_NO_IMAGE_KHR) {
        res.eglError = static_cast<int32_t>(eglGetError());
        res.dropReason = DropReason::kEglImportFailed;
        LOGE("RenderPreview: eglCreateImageKHR failed, error=0x%x", res.eglError);
        GetPreviewTelemetry().OnEglError();
        ReleaseCurrent();
        return res;
    }

    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_eglState.textureId);
    g_glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);

    // Non-blocking ping-pong EXT_disjoint_timer_query when telemetry is enabled.
    bool timerStarted = false;
    int activeTimerSlot = g_eglState.gpuTimerCursor;
    if (trackTelemetry && g_eglState.gpuTimerSupported) {
        const int readSlot = 1 - activeTimerSlot;
        if (g_eglState.gpuTimerInFlight[readSlot]) {
            GLint available = GL_FALSE;
            g_glGetQueryObjectivEXT(g_eglState.gpuTimerQueries[readSlot],
                                    GL_QUERY_RESULT_AVAILABLE_EXT, &available);
            if (available == GL_TRUE) {
                GLint disjoint = GL_FALSE;
                glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
                if (disjoint == GL_TRUE) {
                    ++g_eglState.gpuTimerDisjointCount;
                    g_eglState.lastGpuTimeNs = kUnknownInt64;
                } else {
                    GLuint64 elapsedNs = 0;
                    g_glGetQueryObjectui64vEXT(g_eglState.gpuTimerQueries[readSlot],
                                               GL_QUERY_RESULT_EXT, &elapsedNs);
                    g_eglState.lastGpuTimeNs = static_cast<int64_t>(elapsedNs);
                }
                g_eglState.gpuTimerInFlight[readSlot] = false;
            }
        }
        if (!g_eglState.gpuTimerInFlight[activeTimerSlot]) {
            g_glBeginQueryEXT(GL_TIME_ELAPSED_EXT, g_eglState.gpuTimerQueries[activeTimerSlot]);
            timerStarted = true;
        }
    }

    static const GLfloat kOesTexCoords[8] = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f, 1.0f};
    static const GLfloat kFboTexCoords[8] = {0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f};

    bool usedFboTransparentCopy = false;
    if (useHistoryCopy && g_eglState.gles3Active && g_eglState.blit2dProgram != 0) {
        AHardwareBuffer_Desc hbDesc{};
        AHardwareBuffer_describe(hb, &hbDesc);
        const int32_t texW = static_cast<int32_t>(hbDesc.width);
        const int32_t texH = static_cast<int32_t>(hbDesc.height);
        if (texW > 0 && texH > 0) {
            const HistorySlotPlan plan = g_eglState.historyPool.BeginFrameCopy(
                    texW, texH,
                    record.id.display_generation,
                    record.id.surface_epoch,
                    record.id.mode_epoch);
            const bool fboReady = !plan.needs_reallocate || EnsureHistoryFbos(texW, texH);
            if (fboReady && g_eglState.historyFbo[plan.write_slot] != 0) {
                // Pass 1: Lossless 1:1 sRGB OES -> GL_RGBA8 history FBO copy.
                glBindFramebuffer(GL_FRAMEBUFFER, g_eglState.historyFbo[plan.write_slot]);
                glViewport(0, 0, texW, texH);
                DrawTexturedQuad(g_eglState.program, GL_TEXTURE_EXTERNAL_OES,
                                 g_eglState.textureId, kOesTexCoords);

                // Immediately insert Native Fence after the last OES read and release AImage
                // asynchronously so AImageReader never stalls (maxImages < 5).
                int fenceFd = EGL_NO_NATIVE_FENCE_FD_ANDROID;
                if (g_eglState.nativeFenceSupported && g_eglCreateSyncKHR &&
                    g_eglDupNativeFenceFDANDROID && g_eglDestroySyncKHR) {
                    EGLSyncKHR sync = g_eglCreateSyncKHR(
                            g_eglState.display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
                    if (sync != EGL_NO_SYNC_KHR) {
                        glFlush();
                        fenceFd = g_eglDupNativeFenceFDANDROID(g_eglState.display, sync);
                        g_eglDestroySyncKHR(g_eglState.display, sync);
                    }
                }
                g_eglDestroyImageKHR(g_eglState.display, image);
                image = EGL_NO_IMAGE_KHR;
                if (rawImage) {
                    ReleasePreviewImageAsync(rawImage, fenceFd, true);
                    if (outImageReleased) {
                        *outImageReleased = true;
                    }
                } else if (fenceFd >= 0) {
                    close(fenceFd);
                }

                HistoryFrameMeta meta{};
                meta.width = texW;
                meta.height = texH;
                meta.display_generation = record.id.display_generation;
                meta.surface_epoch = record.id.surface_epoch;
                meta.mode_epoch = record.id.mode_epoch;
                meta.source_timestamp_ns = record.source_timestamp_ns;
                meta.present_monotonic_ns = PreviewTelemetryCollector::MonotonicNowNs();
                meta.capture_seq = record.id.capture_seq;
                meta.valid = true;
                g_eglState.historyPool.CommitFrameCopy(plan.write_slot, meta);

                // Pass 2: Blit GL_RGBA8 history slot to default window surface (1:1 sRGB).
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glViewport(0, 0, g_eglState.surfaceWidth, g_eglState.surfaceHeight);
                glClear(GL_COLOR_BUFFER_BIT);
                DrawTexturedQuad(g_eglState.blit2dProgram, GL_TEXTURE_2D,
                                 g_eglState.historyTex[plan.write_slot], kFboTexCoords);
                usedFboTransparentCopy = true;
            }
        }
    }

    if (!usedFboTransparentCopy) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (g_eglState.surfaceWidth > 0 && g_eglState.surfaceHeight > 0) {
            glViewport(0, 0, g_eglState.surfaceWidth, g_eglState.surfaceHeight);
        }
        glClear(GL_COLOR_BUFFER_BIT);
        DrawTexturedQuad(g_eglState.program, GL_TEXTURE_EXTERNAL_OES,
                         g_eglState.textureId, kOesTexCoords);
    }

    if (timerStarted) {
        g_glEndQueryEXT(GL_TIME_ELAPSED_EXT);
        g_eglState.gpuTimerInFlight[activeTimerSlot] = true;
        g_eglState.gpuTimerCursor = 1 - activeTimerSlot;
    }

    EGLuint64KHR nextFrameId = 0;
    bool capturedFrameId = false;
    if (trackTelemetry && g_eglState.timestampsSupported && g_eglGetNextFrameIdANDROID) {
        capturedFrameId = (g_eglGetNextFrameIdANDROID(
                g_eglState.display, g_eglState.surface, &nextFrameId) == EGL_TRUE);
    }

    if (trackTelemetry) {
        res.swapStartNs = PreviewTelemetryCollector::MonotonicNowNs();
    }
    const EGLBoolean swapOk = eglSwapBuffers(g_eglState.display, g_eglState.surface);
    if (trackTelemetry) {
        res.swapEndNs = PreviewTelemetryCollector::MonotonicNowNs();
    }

    if (swapOk == EGL_FALSE) {
        res.eglError = static_cast<int32_t>(eglGetError());
        res.dropReason = DropReason::kEglSwapFailed;
        LOGE("RenderPreview: eglSwapBuffers failed, error=0x%x", res.eglError);
        GetPreviewTelemetry().OnEglError();
    } else {
        res.submitted = true;
        if (capturedFrameId && outFrameId) {
            *outFrameId = nextFrameId;
        }
    }

    if (image != EGL_NO_IMAGE_KHR) {
        g_eglDestroyImageKHR(g_eglState.display, image);
    }
    ReleaseCurrent();
    return res;
}

void RenderBlank() {
    if (g_eglState.surface == EGL_NO_SURFACE || !MakeSurfaceCurrent("RenderBlank")) {
        return;
    }
    g_eglState.historyPool.InvalidateHistory();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(g_eglState.display, g_eglState.surface);
    ReleaseCurrent();
}

bool RenderSyntheticMidpoint(const InterpolationConfig &cfg, bool trackTelemetry) {
    if (g_eglState.surface == EGL_NO_SURFACE || !g_eglState.gles3Active ||
        !g_eglState.historyPool.HasValidHistoryPair()) {
        return false;
    }
    const int prevSlot = g_eglState.historyPool.PrevSlot();
    const int currSlot = g_eglState.historyPool.CurrSlot();
    if (prevSlot < 0 || currSlot < 0 ||
        g_eglState.historyTex[prevSlot] == 0 || g_eglState.historyTex[currSlot] == 0) {
        return false;
    }
    if (!MakeSurfaceCurrent("RenderSyntheticMidpoint")) {
        return false;
    }
    if (!g_eglState.memcPipeline.EnsureInitialized(g_eglState.colorBufferFloatSupported)) {
        ReleaseCurrent();
        return false;
    }

    bool timerStarted = false;
    int activeTimerSlot = g_eglState.gpuTimerCursor;
    if (trackTelemetry && g_eglState.gpuTimerSupported) {
        const int readSlot = 1 - activeTimerSlot;
        if (g_eglState.gpuTimerInFlight[readSlot]) {
            GLint available = GL_FALSE;
            g_glGetQueryObjectivEXT(g_eglState.gpuTimerQueries[readSlot],
                                    GL_QUERY_RESULT_AVAILABLE_EXT, &available);
            if (available == GL_TRUE) {
                GLint disjoint = GL_FALSE;
                glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
                if (disjoint == GL_TRUE) {
                    ++g_eglState.gpuTimerDisjointCount;
                    g_eglState.lastGpuTimeNs = kUnknownInt64;
                } else {
                    GLuint64 elapsedNs = 0;
                    g_glGetQueryObjectui64vEXT(g_eglState.gpuTimerQueries[readSlot],
                                               GL_QUERY_RESULT_EXT, &elapsedNs);
                    g_eglState.lastGpuTimeNs = static_cast<int64_t>(elapsedNs);
                }
                g_eglState.gpuTimerInFlight[readSlot] = false;
            }
        }
        if (!g_eglState.gpuTimerInFlight[activeTimerSlot]) {
            g_glBeginQueryEXT(GL_TIME_ELAPSED_EXT, g_eglState.gpuTimerQueries[activeTimerSlot]);
            timerStarted = true;
        }
    }

    const bool rendered = g_eglState.memcPipeline.RenderMidpoint(
            g_eglState.historyTex[prevSlot],
            g_eglState.historyTex[currSlot],
            g_eglState.surfaceWidth,
            g_eglState.surfaceHeight,
            cfg.scene_cut_sad_threshold,
            cfg.min_confidence_threshold);

    if (timerStarted) {
        g_glEndQueryEXT(GL_TIME_ELAPSED_EXT);
        g_eglState.gpuTimerInFlight[activeTimerSlot] = true;
        g_eglState.gpuTimerCursor = 1 - activeTimerSlot;
    }

    bool swapped = false;
    if (rendered) {
        swapped = (eglSwapBuffers(g_eglState.display, g_eglState.surface) == EGL_TRUE);
        if (!swapped) {
            LOGE("RenderSyntheticMidpoint: eglSwapBuffers failed, error=0x%x", eglGetError());
            GetPreviewTelemetry().OnEglError();
        }
    }
    ReleaseCurrent();
    return swapped;
}

void RenderLoop() {
    ANativeWindow *window = nullptr;
    auto &telemetry = GetPreviewTelemetry();

    // Render-thread-owned pure C++17 pacer, interpolator, and clock-domain calibrator (default OFF).
    RealFramePacer pacer(BuildCurrentPacerConfig());
    InterpolationScheduler interpolator;
    SourceClockDomainCalibrator clockCalibrator;
    int32_t lastRequestedMode = g_requestedMode.load(std::memory_order_acquire);
    int32_t lastRefreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);

    while (g_renderThreadRunning.load(std::memory_order_acquire)) {
        const int32_t requestedModeRaw = g_requestedMode.load(std::memory_order_acquire);
        const int32_t refreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
        if (requestedModeRaw != lastRequestedMode || refreshMilliHz != lastRefreshMilliHz) {
            pacer.SetConfig(BuildCurrentPacerConfig());
            if (requestedModeRaw != lastRequestedMode) {
                interpolator.Reset();
                interpolator.ClearGpuBudgetTrip();
            }
            lastRequestedMode = requestedModeRaw;
            lastRefreshMilliHz = refreshMilliHz;
        }

        QueuedPreviewItem item{};
        QueuedPreviewItem droppedItem{};
        DropReason droppedReason = DropReason::kNone;
        CandidateFrameMeta presentedMeta{};
        bool notifyPacerPresented = false;
        bool emitSyntheticMidpoint = false;
        ANativeWindow *nextWindow = nullptr;
        bool detach = false;
        bool blank = false;

        {
            std::unique_lock<std::mutex> lock(g_renderMutex);
            auto buildInterpInput = [&](int64_t nowNs, PreviewMode effMode) {
                InterpScheduleInput in{};
                in.now_monotonic_ns = nowNs;
                in.effective_mode = effMode;
                in.has_valid_history_pair = g_eglState.historyPool.HasValidHistoryPair();
                in.queue_has_real_frame = !g_renderQueue.empty();
                in.touch_active = g_touchActive.load(std::memory_order_acquire);
                in.blank_pending = g_pendingBlank;
                in.detach_or_stop_pending = g_pendingDetach || g_pendingWindow != nullptr ||
                                            !g_renderThreadRunning.load(std::memory_order_acquire);
                in.display_generation = g_displayGeneration.load(std::memory_order_acquire);
                in.surface_epoch = g_surfaceEpoch.load(std::memory_order_acquire);
                in.mode_epoch = g_modeEpoch.load(std::memory_order_acquire);
                return in;
            };

            auto resolveEffectiveWithBudget = [&](PreviewMode reqMode, int32_t refreshMHz) {
                GuardedModeResult res = ResolveGuardedPreviewMode(
                        reqMode,
                        g_hasPreview.load(std::memory_order_acquire),
                        g_touchActive.load(std::memory_order_acquire),
                        CurrentGuardState(),
                        refreshMHz,
                        g_gles3ActiveAtomic.load(std::memory_order_acquire));
                if (res.effective_mode == PreviewMode::kOpticalFlow60 &&
                    interpolator.IsGpuBudgetExceeded()) {
                    if (refreshMHz > 0) {
                        res.effective_mode = PreviewMode::kRealFramePacing;
                    } else {
                        res.effective_mode = PreviewMode::kPassthroughOff;
                    }
                    res.effective_reason = ActiveModeReason::kThermalOrBudgetFallback;
                }
                return res;
            };

            if (g_renderQueue.empty() && g_pendingWindow == nullptr &&
                !g_pendingDetach && !g_pendingBlank) {
                const auto preGuarded = resolveEffectiveWithBudget(
                        CurrentRequestedMode(),
                        g_displayRefreshMilliHz.load(std::memory_order_acquire));
                const int64_t preNowNs = PreviewTelemetryCollector::MonotonicNowNs();
                const InterpDecision preDec = interpolator.Evaluate(
                        buildInterpInput(preNowNs, preGuarded.effective_mode));
                if (preDec.action == InterpAction::kEmitSyntheticMidpoint) {
                    emitSyntheticMidpoint = true;
                } else if (preDec.action == InterpAction::kWaitUntilMidpoint &&
                           preDec.wait_until_monotonic_ns > preNowNs) {
                    const uint64_t observedRev = g_controlRevision;
                    const auto wakePoint = std::chrono::steady_clock::now() +
                                           std::chrono::nanoseconds(
                                                   preDec.wait_until_monotonic_ns - preNowNs);
                    g_renderCv.wait_until(lock, wakePoint, [&] {
                        return g_controlRevision != observedRev ||
                               !g_renderThreadRunning.load(std::memory_order_acquire) ||
                               !g_renderQueue.empty() || g_pendingWindow != nullptr ||
                               g_pendingDetach || g_pendingBlank;
                    });
                    if (!g_renderThreadRunning.load(std::memory_order_acquire)) {
                        break;
                    }
                    // Re-check midpoint after waking if still idle.
                    if (g_renderQueue.empty() && g_pendingWindow == nullptr &&
                        !g_pendingDetach && !g_pendingBlank) {
                        const auto postGuarded = resolveEffectiveWithBudget(
                                CurrentRequestedMode(),
                                g_displayRefreshMilliHz.load(std::memory_order_acquire));
                        const int64_t postNowNs = PreviewTelemetryCollector::MonotonicNowNs();
                        const InterpDecision postDec = interpolator.Evaluate(
                                buildInterpInput(postNowNs, postGuarded.effective_mode));
                        if (postDec.action == InterpAction::kEmitSyntheticMidpoint) {
                            emitSyntheticMidpoint = true;
                        } else {
                            continue;
                        }
                    }
                } else {
                    g_renderCv.wait(lock, [] {
                        return !g_renderThreadRunning.load(std::memory_order_acquire) ||
                               !g_renderQueue.empty() || g_pendingWindow != nullptr ||
                               g_pendingDetach || g_pendingBlank;
                    });
                }
            }

            if (!g_renderThreadRunning.load(std::memory_order_acquire)) {
                break;
            }

            if (emitSyntheticMidpoint) {
                // Skip queue/window processing and execute midpoint synthesis below.
            } else {

            // Re-sync pacer config after waking in case mode, guard, or refresh changed while idle.
            const PreviewMode wakeRequested = CurrentRequestedMode();
            const int32_t wakeRefresh = g_displayRefreshMilliHz.load(std::memory_order_acquire);
            const auto guarded = resolveEffectiveWithBudget(wakeRequested, wakeRefresh);
            const bool wakeEnhanced = (guarded.effective_mode != PreviewMode::kPassthroughOff);
            if (static_cast<int32_t>(wakeRequested) != lastRequestedMode ||
                wakeRefresh != lastRefreshMilliHz ||
                pacer.GetConfig().enabled != wakeEnhanced) {
                pacer.SetConfig(BuildCurrentPacerConfig());
                lastRequestedMode = static_cast<int32_t>(wakeRequested);
                lastRefreshMilliHz = wakeRefresh;
            }

            detach = g_pendingDetach;
            g_pendingDetach = false;
            nextWindow = g_pendingWindow;
            g_pendingWindow = nullptr;
            blank = g_pendingBlank;
            g_pendingBlank = false;

            if (detach || nextWindow) {
                pacer.Reset(ResetTrigger::kSurfaceDetachOrSwap,
                            PreviewTelemetryCollector::MonotonicNowNs());
                interpolator.Reset();
                clockCalibrator.Reset();
            }
            if (blank) {
                pacer.Reset(ResetTrigger::kBlank, PreviewTelemetryCollector::MonotonicNowNs());
                interpolator.Reset();
                clockCalibrator.Reset();
            }

            if (!detach && !nextWindow && !blank && !g_renderQueue.empty()) {
                if (!wakeEnhanced) {
                    // Default OFF or guard-preempted passthrough: immediate latest-wins, zero wait.
                    if (g_eglState.historyPool.HasCurrentFrame()) {
                        g_eglState.historyPool.InvalidateHistory();
                        interpolator.Reset();
                    }
                    SyncTelemetryStateLocked(g_hasPreview.load(std::memory_order_acquire),
                                             guarded.effective_mode,
                                             guarded.effective_reason);
                    item = g_renderQueue.front();
                    g_renderQueue.pop();
                    g_renderingImage = item.image;
                } else {
                    // P1+ pacing path: peek metadata WITHOUT dequeuing AImage until presentation time.
                    const QueuedPreviewItem &front = g_renderQueue.front();
                    const int64_t nowNs = PreviewTelemetryCollector::MonotonicNowNs();
                    PacerInput input{};
                    input.now_monotonic_ns = nowNs;
                    input.last_vsync_monotonic_ns = g_vsyncMonitor.LastVsyncNs();
                    input.next_vsync_monotonic_ns = g_vsyncMonitor.NextVsyncNs();
                    input.has_candidate = true;
                    input.candidate.id = front.record.id;
                    input.candidate.source_timestamp_ns = front.record.source_timestamp_ns;
                    input.candidate.acquire_monotonic_ns = front.record.acquire_monotonic_ns;
                    input.candidate.enqueue_monotonic_ns = front.record.enqueue_monotonic_ns;
                    input.candidate.valid = true;
                    input.touch_active = g_touchActive.load(std::memory_order_acquire);
                    input.blank_pending = g_pendingBlank;
                    input.detach_or_stop_pending = g_pendingDetach || g_pendingWindow != nullptr ||
                                                   !g_renderThreadRunning.load(std::memory_order_acquire);
                    input.active_epoch = CurrentActiveEpoch();

                    const PacerDecision decision = pacer.Evaluate(input);
                    const PreviewMode resolvedMode =
                            (decision.effective_mode == PreviewMode::kRealFramePacing)
                                    ? guarded.effective_mode
                                    : decision.effective_mode;
                    const ActiveModeReason resolvedReason =
                            (decision.effective_mode == PreviewMode::kRealFramePacing)
                                    ? guarded.effective_reason
                                    : decision.effective_reason;
                    SyncTelemetryStateLocked(g_hasPreview.load(std::memory_order_acquire),
                                             resolvedMode,
                                             resolvedReason);

                    if (decision.action == PacerAction::kPresentNow) {
                        item = g_renderQueue.front();
                        g_renderQueue.pop();
                        g_renderingImage = item.image;
                        item.record.target_deadline_monotonic_ns = decision.target_present_monotonic_ns;
                        presentedMeta = input.candidate;
                        notifyPacerPresented = true;
                    } else if (decision.action == PacerAction::kWaitUntilDeadline) {
                        // AImage remains in 1-slot queue so overwrite, drain, stop, blank,
                        // detach, generation change, guard, or touch preempt cancels immediately.
                        const int64_t deltaNs = decision.wait_until_monotonic_ns - nowNs;
                        if (deltaNs > 0) {
                            const uint64_t observedRev = g_controlRevision;
                            const uint64_t observedVsyncTick =
                                    g_vsyncTickSeq.load(std::memory_order_acquire);
                            const auto wakePoint = std::chrono::steady_clock::now() +
                                                   std::chrono::nanoseconds(deltaNs);
                            g_vsyncWaitActive.store(true, std::memory_order_release);
                            g_renderCv.wait_until(lock, wakePoint, [&] {
                                return g_controlRevision != observedRev ||
                                       g_vsyncTickSeq.load(std::memory_order_acquire) != observedVsyncTick ||
                                       !g_renderThreadRunning.load(std::memory_order_acquire);
                            });
                            g_vsyncWaitActive.store(false, std::memory_order_release);
                        }
                        continue;
                    } else if (decision.action == PacerAction::kDropCandidate) {
                        droppedItem = g_renderQueue.front();
                        g_renderQueue.pop();
                        droppedReason = decision.drop_reason;
                    } else {
                        // kWaitForFrame / kReset: never repeat swap; re-evaluate next iteration.
                        continue;
                    }
                }
            } else if (!g_renderQueue.empty() && !wakeEnhanced) {
                item = g_renderQueue.front();
                g_renderQueue.pop();
                g_renderingImage = item.image;
            }
            }  // end if (!emitSyntheticMidpoint)
        }

        if (emitSyntheticMidpoint) {
            const bool telemetryOn = telemetry.IsEnabled();
            if (RenderSyntheticMidpoint(interpolator.GetConfig(), telemetryOn)) {
                const int64_t synthNowNs = PreviewTelemetryCollector::MonotonicNowNs();
                interpolator.OnSyntheticFrameEmitted(synthNowNs);
                if (g_eglState.gpuTimerSupported && g_eglState.lastGpuTimeNs > 0) {
                    interpolator.ObserveGpuTimeNs(g_eglState.lastGpuTimeNs);
                }
                if (telemetryOn) {
                    telemetry.OnPreviewSyntheticFrameSubmitted(false);
                }
            } else {
                // Avoid spinning if MEMC init or swap failed.
                interpolator.OnSyntheticFrameEmitted(PreviewTelemetryCollector::MonotonicNowNs());
            }
            continue;
        }

        if (droppedItem.image) {
            if (telemetry.IsEnabled() && droppedItem.hasRecord) {
                droppedItem.record.drop_reason = droppedReason;
                telemetry.OnPreviewDropped(droppedReason);
                telemetry.RecordFrame(droppedItem.record);
            }
            ReleasePreviewImage(droppedItem.image);
            continue;
        }

        if (detach || nextWindow) {
            DetachWindow();
            if (window) {
                ANativeWindow_release(window);
                window = nullptr;
            }
        }
        if (nextWindow) {
            window = nextWindow;
            if (!AttachWindow(window)) {
                ANativeWindow_release(window);
                window = nullptr;
            }
        }

        if (blank) {
            FlushPendingTimestampsAsUnknown();
            RenderBlank();
        }
        if (item.image) {
            const bool telemetryOn = telemetry.IsEnabled();
            if (telemetryOn) {
                telemetry.OnPreviewDequeued();
                item.record.dequeue_monotonic_ns = PreviewTelemetryCollector::MonotonicNowNs();
            }

            if (item.hasRecord && item.record.source_timestamp_ns > 0 &&
                item.record.acquire_monotonic_ns > 0) {
                const bool prevCal = g_sourceDomainCalibrated.load(std::memory_order_acquire);
                const bool nowCal = clockCalibrator.Observe(
                        item.record.source_timestamp_ns, item.record.acquire_monotonic_ns);
                if (nowCal != prevCal) {
                    g_sourceDomainCalibrated.store(nowCal, std::memory_order_release);
                    telemetry.SetCapabilities(
                            g_eglState.timestampsSupported, g_eglState.gpuTimerSupported, nowCal);
                }
            }

            const int64_t currentGen = g_displayGeneration.load(std::memory_order_acquire);
            const uint64_t currentSurfaceEpoch = g_surfaceEpoch.load(std::memory_order_acquire);
            DropReason staleReason = DropReason::kNone;
            if (item.hasRecord && currentGen > 0 && item.record.id.display_generation != currentGen) {
                staleReason = DropReason::kStaleGeneration;
            } else if (item.hasRecord && item.record.id.surface_epoch != currentSurfaceEpoch) {
                staleReason = DropReason::kStaleSurfaceEpoch;
            }

            bool imageAlreadyReleased = false;
            if (staleReason != DropReason::kNone) {
                if (telemetryOn) {
                    item.record.drop_reason = staleReason;
                    telemetry.OnPreviewDropped(staleReason);
                    telemetry.RecordFrame(item.record);
                }
            } else {
                AHardwareBuffer *hb = nullptr;
                if (AImage_getHardwareBuffer(item.image, &hb) == AMEDIA_OK && hb) {
                    const uint64_t telemetrySessionEpoch = telemetry.SessionEpoch();
                    const PreviewMode effectiveNow = PreviewModeFromInt(
                            g_effectiveMode.load(std::memory_order_acquire));
                    const bool useHistoryCopy =
                            (effectiveNow == PreviewMode::kTransparentCopy ||
                             effectiveNow == PreviewMode::kOpticalFlow60);
                    EGLuint64KHR frameId = 0;
                    const RenderResult res = RenderPreview(
                            item.image, hb, useHistoryCopy, item.record,
                            telemetryOn, &frameId, &imageAlreadyReleased);
                    if (res.submitted) {
                        const int64_t presentedNs = (res.swapEndNs != kUnknownInt64)
                                ? res.swapEndNs
                                : PreviewTelemetryCollector::MonotonicNowNs();
                        if (notifyPacerPresented) {
                            pacer.NotifyPresented(presentedMeta, presentedNs);
                        }
                        if (useHistoryCopy) {
                            interpolator.OnRealFramePresented(
                                    presentedNs,
                                    item.record.source_timestamp_ns,
                                    item.record.id.display_generation,
                                    item.record.id.surface_epoch,
                                    item.record.id.mode_epoch);
                        }
                    }
                    if (telemetryOn && telemetry.IsEnabled() &&
                        telemetry.SessionEpoch() == telemetrySessionEpoch) {
                        item.record.swap_start_monotonic_ns = res.swapStartNs;
                        item.record.swap_end_monotonic_ns = res.swapEndNs;
                        item.record.egl_error = res.eglError;
                        if (res.submitted) {
                            if (g_eglState.timestampsSupported && frameId != 0) {
                                EnqueuePendingTimestamp(frameId, telemetrySessionEpoch, item.record);
                            } else {
                                item.record.actual_present_monotonic_ns = kUnknownInt64;
                                telemetry.OnPreviewRealFrameSubmitted(false);
                                telemetry.RecordFrame(item.record);
                            }
                        } else {
                            item.record.drop_reason = res.dropReason;
                            telemetry.OnPreviewDropped(res.dropReason);
                            telemetry.RecordFrame(item.record);
                        }
                    }
                } else if (telemetryOn) {
                    item.record.drop_reason = DropReason::kNoHardwareBuffer;
                    telemetry.OnPreviewDropped(DropReason::kNoHardwareBuffer);
                    telemetry.RecordFrame(item.record);
                }
            }

            if (!imageAlreadyReleased) {
                ReleasePreviewImage(item.image);
            }
            {
                std::lock_guard<std::mutex> lock(g_renderMutex);
                g_renderingImage = nullptr;
            }
            g_renderDoneCv.notify_all();
        }
    }

    pacer.Reset(ResetTrigger::kShutdown, PreviewTelemetryCollector::MonotonicNowNs());
    RenderBlank();
    DetachWindow();
    if (window) {
        ANativeWindow_release(window);
    }
    DestroyEgl();
}

}  // namespace

void SetPreviewSurface(JNIEnv *env, jobject jSurface) {
    std::lock_guard<std::mutex> lock(g_previewMutex);

    if (g_previewSurfaceObj && env && env->IsSameObject(jSurface, g_previewSurfaceObj)) {
        return;
    }

    if (g_previewSurfaceObj && env) {
        env->DeleteGlobalRef(g_previewSurfaceObj);
        g_previewSurfaceObj = nullptr;
    }

    ANativeWindow *window = nullptr;
    if (jSurface && env) {
        window = ANativeWindow_fromSurface(env, jSurface);
        if (window) {
            g_previewSurfaceObj = env->NewGlobalRef(jSurface);
        } else {
            LOGE("SetPreviewSurface: ANativeWindow_fromSurface failed");
        }
    }

    const bool hasPreview = (window != nullptr);
    g_hasPreview.store(hasPreview, std::memory_order_release);
    g_surfaceEpoch.fetch_add(1, std::memory_order_acq_rel);

    {
        std::lock_guard<std::mutex> queueLock(g_renderMutex);
        DrainPreviewQueueLocked(DropReason::kDrainOrShutdown);
        if (g_pendingWindow) {
            ANativeWindow_release(g_pendingWindow);
        }
        g_pendingWindow = window;
        g_pendingDetach = true;
        ++g_controlRevision;
        SyncTelemetryDefaultLocked(hasPreview);
    }

    if (window && !g_renderThreadRunning.load(std::memory_order_acquire)) {
        if (g_renderThread.joinable()) {
            g_renderThread.join();
        }
        g_renderThreadRunning.store(true, std::memory_order_release);
        g_renderThread = std::thread(RenderLoop);
    }
    g_vsyncMonitor.SetActive(hasPreview && CurrentRequestedMode() != PreviewMode::kPassthroughOff);
    g_renderCv.notify_all();
}

void ShutdownPreview(JNIEnv *env) {
    std::lock_guard<std::mutex> lock(g_previewMutex);
    g_hasPreview.store(false, std::memory_order_release);
    g_surfaceEpoch.fetch_add(1, std::memory_order_acq_rel);
    g_vsyncMonitor.Shutdown();
    if (g_previewSurfaceObj && env) {
        env->DeleteGlobalRef(g_previewSurfaceObj);
        g_previewSurfaceObj = nullptr;
    }
    bool wasRunning = false;
    {
        std::lock_guard<std::mutex> queueLock(g_renderMutex);
        DrainPreviewQueueLocked(DropReason::kDrainOrShutdown);
        if (g_pendingWindow) {
            ANativeWindow_release(g_pendingWindow);
            g_pendingWindow = nullptr;
        }
        ++g_controlRevision;
        g_effectiveMode.store(static_cast<int32_t>(PreviewMode::kPassthroughOff), std::memory_order_release);
        g_effectiveReason.store(static_cast<int32_t>(ActiveModeReason::kShutdown), std::memory_order_release);
        GetPreviewTelemetry().SetModeState(
                PreviewMode::kPassthroughOff,
                PreviewMode::kPassthroughOff,
                ActiveModeReason::kShutdown,
                g_modeEpoch.load(std::memory_order_acquire));
        wasRunning = g_renderThreadRunning.exchange(false, std::memory_order_acq_rel);
    }

    if (wasRunning) {
        g_renderCv.notify_all();
        if (g_renderThread.joinable()) {
            g_renderThread.join();
        }
    }
}

bool IsPreviewEnabled() {
    return g_hasPreview.load(std::memory_order_acquire);
}

bool DispatchPreview(AImage *image) {
    PreviewFrameRecord empty{};
    return DispatchPreview(image, empty);
}

bool DispatchPreview(AImage *image, const PreviewFrameRecord &record) {
    if (!image || !g_hasPreview.load(std::memory_order_acquire)) {
        return false;
    }

    auto &telemetry = GetPreviewTelemetry();
    const bool telemetryOn = telemetry.IsEnabled();
    const bool enhancedOn = (CurrentRequestedMode() != PreviewMode::kPassthroughOff);

    QueuedPreviewItem incoming{};
    incoming.image = image;
    incoming.hasRecord = true;
    incoming.record = record;
    incoming.record.id.run_id = g_runId.load(std::memory_order_acquire);
    incoming.record.id.surface_epoch = g_surfaceEpoch.load(std::memory_order_acquire);
    incoming.record.id.mode_epoch = g_modeEpoch.load(std::memory_order_acquire);
    if (telemetryOn || enhancedOn) {
        incoming.record.enqueue_monotonic_ns = PreviewTelemetryCollector::MonotonicNowNs();
    }

    QueuedPreviewItem overwritten{};
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        if (!g_hasPreview.load(std::memory_order_acquire)) {
            return false;
        }
        if (!g_renderQueue.empty()) {
            overwritten = g_renderQueue.front();
            g_renderQueue.pop();
        }
        g_renderQueue.push(incoming);
        ++g_controlRevision;
    }

    if (telemetryOn) {
        telemetry.OnPreviewEnqueued();
    }
    if (overwritten.image) {
        if (telemetryOn && overwritten.hasRecord) {
            overwritten.record.drop_reason = DropReason::kQueueOverwritten;
            telemetry.OnPreviewQueueOverwritten();
            telemetry.RecordFrame(overwritten.record);
        }
        ReleasePreviewImage(overwritten.image);
    }
    g_renderCv.notify_one();
    return true;
}

bool DrainPreviewQueue(int timeoutMs) {
    std::unique_lock<std::mutex> lock(g_renderMutex);
    DrainPreviewQueueLocked(DropReason::kDrainOrShutdown);
    ++g_controlRevision;
    g_renderCv.notify_all();
    return g_renderDoneCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                   [] { return g_renderingImage == nullptr; });
}

void BlankPreview(int64_t expectedFrameCount) {
    if (!g_hasPreview.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        if (GetFrameCount() != expectedFrameCount) {
            return;
        }
        DrainPreviewQueueLocked(DropReason::kBlankRequested);
        g_pendingBlank = true;
        ++g_controlRevision;
    }
    g_renderCv.notify_one();
}

void SetPreviewRunId(uint64_t runId) {
    g_runId.store(runId, std::memory_order_release);
    std::lock_guard<std::mutex> lock(g_renderMutex);
    ++g_controlRevision;
    SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
}

void NotifyPreviewDisplayGenerationChanged(int64_t generation) {
    const int64_t normalized = generation > 0 ? generation : 0;
    const int64_t prev = g_displayGeneration.exchange(normalized, std::memory_order_acq_rel);
    if (prev == normalized) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        DrainPreviewQueueLocked(DropReason::kStaleGeneration);
        ++g_controlRevision;
        SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
    }
    g_renderCv.notify_all();
}

void SetPreviewTelemetryDebugEnabled(bool enabled) {
    auto &telemetry = GetPreviewTelemetry();
    telemetry.SetIsRealDevice(true);
    telemetry.SetEnabled(enabled);
    std::lock_guard<std::mutex> lock(g_renderMutex);
    SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
}

bool IsPreviewTelemetryDebugEnabled() {
    return GetPreviewTelemetry().IsEnabled();
}

std::string ExportPreviewTelemetrySummaryJson() {
    return GetPreviewTelemetry().ExportSummaryJson();
}

void ResetPreviewTelemetry() {
    GetPreviewTelemetry().Reset();
}

void SetPreviewSmoothnessMode(int32_t mode) {
    const PreviewMode normalized = PreviewModeFromInt(mode);
    const int32_t normalizedRaw = static_cast<int32_t>(normalized);
    const int32_t prev = g_requestedMode.exchange(normalizedRaw, std::memory_order_acq_rel);
    if (prev != normalizedRaw) {
        g_modeEpoch.fetch_add(1, std::memory_order_acq_rel);
    }
    const bool hasPreview = g_hasPreview.load(std::memory_order_acquire);
    g_vsyncMonitor.SetActive(hasPreview && normalized != PreviewMode::kPassthroughOff);
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        ++g_controlRevision;
        SyncTelemetryDefaultLocked(hasPreview);
    }
    g_renderCv.notify_all();
}

int32_t GetPreviewSmoothnessMode() {
    return g_requestedMode.load(std::memory_order_acquire);
}

void SetPreviewPacingDebugEnabled(bool enabled) {
    SetPreviewSmoothnessMode(enabled
            ? static_cast<int32_t>(PreviewMode::kRealFramePacing)
            : static_cast<int32_t>(PreviewMode::kPassthroughOff));
}

bool IsPreviewPacingDebugEnabled() {
    return CurrentRequestedMode() != PreviewMode::kPassthroughOff;
}

void SetPreviewGuardState(bool thermalThrottle, bool thermalCritical, bool pipOrHidden, bool staleGuardBlocked) {
    const bool changed =
            (g_guardThermalThrottle.exchange(thermalThrottle, std::memory_order_acq_rel) != thermalThrottle) ||
            (g_guardThermalCritical.exchange(thermalCritical, std::memory_order_acq_rel) != thermalCritical) ||
            (g_guardPipOrHidden.exchange(pipOrHidden, std::memory_order_acq_rel) != pipOrHidden) ||
            (g_guardStaleBlocked.exchange(staleGuardBlocked, std::memory_order_acq_rel) != staleGuardBlocked);
    if (changed) {
        {
            std::lock_guard<std::mutex> lock(g_renderMutex);
            ++g_controlRevision;
            SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
        }
        g_renderCv.notify_all();
    }
}

std::string GetPreviewStatusJson() {
    const PreviewMode requested = CurrentRequestedMode();
    const PreviewMode effective = PreviewModeFromInt(g_effectiveMode.load(std::memory_order_acquire));
    const auto reason = static_cast<ActiveModeReason>(g_effectiveReason.load(std::memory_order_acquire));
    const int32_t milliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
    const double refreshHz = (milliHz > 0) ? (static_cast<double>(milliHz) / 1000.0) : 0.0;
    std::ostringstream oss;
    oss << '{';
    oss << "\"requestedMode\":\"" << PreviewModeName(requested) << "\",";
    oss << "\"effectiveMode\":\"" << PreviewModeName(effective) << "\",";
    oss << "\"effectiveReason\":\"" << ActiveModeReasonName(reason) << "\",";
    oss << "\"modeEpoch\":" << g_modeEpoch.load(std::memory_order_acquire) << ',';
    if (refreshHz > 0.0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", refreshHz);
        oss << "\"displayRefreshHz\":" << buf << ',';
    } else {
        oss << "\"displayRefreshHz\":null,";
    }
    oss << "\"touchActive\":" << (g_touchActive.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"thermalThrottle\":" << (g_guardThermalThrottle.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"thermalCritical\":" << (g_guardThermalCritical.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"pipOrHidden\":" << (g_guardPipOrHidden.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"staleGuardBlocked\":" << (g_guardStaleBlocked.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"vsyncAvailable\":" << (g_vsyncMonitor.IsAvailable() ? "true" : "false") << ',';
    oss << "\"gpuTimerAvailable\":" << (g_gpuTimerSupportedAtomic.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"gles3Active\":" << (g_gles3ActiveAtomic.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"nativeFenceAvailable\":" << (g_nativeFenceSupportedAtomic.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"colorBufferFloatAvailable\":" << (g_colorBufferFloatAtomic.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"historyPoolAllocated\":" << (g_historyPoolAllocatedAtomic.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"sourceDomainCalibrated\":" << (g_sourceDomainCalibrated.load(std::memory_order_acquire) ? "true" : "false") << ',';
    oss << "\"telemetryEnabled\":" << (GetPreviewTelemetry().IsEnabled() ? "true" : "false");
    oss << '}';
    return oss.str();
}

void NotifyPreviewTouchActive(bool active) {
    const bool prev = g_touchActive.exchange(active, std::memory_order_acq_rel);
    if (active && !prev) {
        GetPreviewTelemetry().OnPreviewTouchPreempted();
    }
    if (prev != active) {
        {
            std::lock_guard<std::mutex> lock(g_renderMutex);
            ++g_controlRevision;
            SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
        }
        g_renderCv.notify_all();
    }
}

void SetPreviewDisplayRefreshRateHz(float refreshHz) {
    const int32_t milliHz = (std::isfinite(refreshHz) && refreshHz > 0.0f)
            ? static_cast<int32_t>(std::lround(static_cast<double>(refreshHz) * 1000.0))
            : 0;
    g_displayRefreshMilliHz.store(milliHz, std::memory_order_release);
    GetPreviewTelemetry().SetDisplayRefreshHz(static_cast<double>(milliHz) / 1000.0);
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        ++g_controlRevision;
        SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
    }
    g_renderCv.notify_all();
}
