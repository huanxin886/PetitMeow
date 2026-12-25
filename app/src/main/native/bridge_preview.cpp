#include "bridge_preview_internal.h"

namespace preview_internal {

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

std::mutex g_previewMutex;
std::atomic<bool> g_hasPreview{false};
std::atomic<int32_t> g_previewMinIntervalMs{16};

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
std::atomic<bool> g_memcShaderFailedAtomic{false};
std::atomic<bool> g_gpuBudgetTrippedAtomic{false};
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

int32_t ReadDisplayRefreshMilliHz() {
    return g_displayRefreshMilliHz.load(std::memory_order_acquire);
}

void OnVsyncTickNotify() {
    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        g_vsyncTickSeq.fetch_add(1, std::memory_order_acq_rel);
        shouldNotify = g_vsyncWaitActive.load(std::memory_order_relaxed);
    }
    if (shouldNotify) {
        g_renderCv.notify_one();
    }
}

PreviewVsyncMonitor g_vsyncMonitor(&ReadDisplayRefreshMilliHz, &OnVsyncTickNotify);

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

GuardedModeResult ResolveCurrentGuardedMode(PreviewMode reqMode, bool surfaceAttached, int32_t refreshMHz) {
    GuardedModeResult res = ResolveGuardedPreviewMode(
            reqMode,
            surfaceAttached,
            g_touchActive.load(std::memory_order_acquire),
            CurrentGuardState(),
            refreshMHz,
            g_gles3ActiveAtomic.load(std::memory_order_acquire),
            g_memcShaderFailedAtomic.load(std::memory_order_acquire));
    if (IsOpticalFlowMode(res.effective_mode) &&
        g_gpuBudgetTrippedAtomic.load(std::memory_order_acquire)) {
        res.effective_mode = (refreshMHz > 0) ? PreviewMode::kRealFramePacing : PreviewMode::kPassthroughOff;
        res.effective_reason = ActiveModeReason::kThermalOrBudgetFallback;
    }
    return res;
}

PacerConfig BuildCurrentPacerConfig() {
    PacerConfig cfg{};
    const int32_t milliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
    const auto resolved = ResolveCurrentGuardedMode(
            CurrentRequestedMode(),
            g_hasPreview.load(std::memory_order_acquire),
            milliHz);
    cfg.enabled = (resolved.effective_mode != PreviewMode::kPassthroughOff);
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
    const auto resolved = ResolveCurrentGuardedMode(
            CurrentRequestedMode(),
            surfaceAttached,
            g_displayRefreshMilliHz.load(std::memory_order_acquire));
    SyncTelemetryStateLocked(surfaceAttached, resolved.effective_mode, resolved.effective_reason);
}

void ReleaseQueuedPreviewItem(QueuedPreviewItem &item) {
    if (item.image) {
        ReleasePreviewImage(item.image);
        item.image = nullptr;
    }
    if (item.borrowedHb) {
        AHardwareBuffer_release(item.borrowedHb);
        item.borrowedHb = nullptr;
    }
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
        ReleaseQueuedPreviewItem(item);
    }
}


}  // namespace preview_internal

using namespace preview_internal;

void SetPreviewSurface(JNIEnv *env, jobject jSurface) {
    std::lock_guard<std::mutex> lock(g_previewMutex);

    ANativeWindow *window = nullptr;
    if (jSurface && env) {
        window = ANativeWindow_fromSurface(env, jSurface);
        if (!window) {
            LOGE("SetPreviewSurface: ANativeWindow_fromSurface failed");
        }
    }

    const bool hasPreview = (window != nullptr);
    g_hasPreview.store(hasPreview, std::memory_order_release);
    g_surfaceEpoch.fetch_add(1, std::memory_order_acq_rel);

    {
        std::lock_guard<std::mutex> queueLock(g_renderMutex);
        DrainPreviewQueueLocked(DropReason::kDrainOrShutdown);
        // 静止画面没有新合成就没有回调，换上新窗口时拿最新已采集的硬件缓冲补画一帧，否则一直黑到应用自己重绘；
        // 持着队列锁入队，迟到的旧帧才不会盖掉刚入队的新帧
        if (window) {
            AHardwareBuffer *latestHb = AcquireLatestPreviewHardwareBuffer();
            if (latestHb) {
                QueuedPreviewItem redraw{};
                redraw.borrowedHb = latestHb;
                redraw.hasRecord = false;
                g_renderQueue.push(redraw);
            }
        }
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

void SetPreviewMinIntervalMs(int32_t intervalMs) {
    const int32_t clamped = (intervalMs < 16) ? 16 : (intervalMs > 1000 ? 1000 : intervalMs);
    const int32_t prev = g_previewMinIntervalMs.exchange(clamped, std::memory_order_acq_rel);
    if (prev != clamped) {
        {
            std::lock_guard<std::mutex> lock(g_renderMutex);
            ++g_controlRevision;
        }
        g_renderCv.notify_all();
    }
}

void ShutdownPreview(JNIEnv *env) {
    std::lock_guard<std::mutex> lock(g_previewMutex);
    (void) env;
    g_hasPreview.store(false, std::memory_order_release);
    g_surfaceEpoch.fetch_add(1, std::memory_order_acq_rel);
    g_vsyncMonitor.Shutdown();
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
    if (overwritten.image || overwritten.borrowedHb) {
        if (telemetryOn && overwritten.hasRecord) {
            overwritten.record.drop_reason = DropReason::kQueueOverwritten;
            telemetry.OnPreviewQueueOverwritten();
            telemetry.RecordFrame(overwritten.record);
        }
        ReleaseQueuedPreviewItem(overwritten);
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
        g_gpuBudgetTrippedAtomic.store(false, std::memory_order_release);
        if (normalized == PreviewMode::kPassthroughOff) {
            g_memcShaderFailedAtomic.store(false, std::memory_order_release);
        }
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
