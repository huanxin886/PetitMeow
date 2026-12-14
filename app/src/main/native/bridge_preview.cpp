#include "bridge_preview.h"

#include "bridge_frame_buffer.h"
#include "preview_pacer.h"
#include "preview_telemetry.h"

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <media/NdkImageReader.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <queue>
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

namespace {

using namespace petit::preview;

using GetNextFrameIdAndroidFn = EGLBoolean(EGLAPIENTRY *)(EGLDisplay, EGLSurface, EGLuint64KHR *);
using GetFrameTimestampsAndroidFn = EGLBoolean(EGLAPIENTRY *)(
        EGLDisplay, EGLSurface, EGLuint64KHR, EGLint, const EGLint *, EGLnsecsANDROID *);

PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC g_eglGetNativeClientBufferANDROID = nullptr;
PFNEGLCREATEIMAGEKHRPROC g_eglCreateImageKHR = nullptr;
PFNEGLDESTROYIMAGEKHRPROC g_eglDestroyImageKHR = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC g_glEGLImageTargetTexture2DOES = nullptr;
GetNextFrameIdAndroidFn g_eglGetNextFrameIdANDROID = nullptr;
GetFrameTimestampsAndroidFn g_eglGetFrameTimestampsANDROID = nullptr;

struct EGLState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLConfig config = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLuint program = 0;
    GLuint textureId = 0;
    bool timestampsSupported = false;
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

struct PendingTimestampEntry {
    bool active = false;
    EGLuint64KHR frameId = 0;
    int retries = 0;
    PreviewFrameRecord record{};
};

constexpr size_t kPendingTimestampCapacity = 8;
constexpr int kMaxTimestampPollRetries = 6;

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

jobject g_previewSurfaceObj = nullptr;
std::mutex g_previewMutex;
std::atomic<bool> g_hasPreview{false};

// Session / epoch tracking (all debug features default strictly OFF).
std::atomic<uint64_t> g_runId{0};
std::atomic<int64_t> g_displayGeneration{0};
std::atomic<uint64_t> g_surfaceEpoch{0};
std::atomic<uint64_t> g_modeEpoch{1};
std::atomic<bool> g_pacingDebugEnabled{false};
std::atomic<bool> g_touchActive{false};
std::atomic<int32_t> g_displayRefreshMilliHz{0};

EGLState g_eglState;
PendingTimestampEntry g_pendingTimestamps[kPendingTimestampCapacity]{};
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

FrameIdentity CurrentActiveEpoch() {
    FrameIdentity epoch{};
    epoch.run_id = g_runId.load(std::memory_order_acquire);
    epoch.display_generation = g_displayGeneration.load(std::memory_order_acquire);
    epoch.surface_epoch = g_surfaceEpoch.load(std::memory_order_acquire);
    epoch.capture_seq = kUnknownInt64;
    epoch.mode_epoch = g_modeEpoch.load(std::memory_order_acquire);
    return epoch;
}

PacerConfig BuildCurrentPacerConfig() {
    PacerConfig cfg{};
    cfg.enabled = g_pacingDebugEnabled.load(std::memory_order_acquire);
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

    const PreviewMode requested = g_pacingDebugEnabled.load(std::memory_order_acquire)
            ? PreviewMode::kRealFramePacing
            : PreviewMode::kPassthroughOff;
    if (!surfaceAttached) {
        telemetry.SetModeState(requested, PreviewMode::kPassthroughOff,
                               ActiveModeReason::kSurfaceDetached, modeEpoch);
        return;
    }
    telemetry.SetModeState(requested, effectiveMode, effectiveReason, modeEpoch);
}

void SyncTelemetryDefaultLocked(bool surfaceAttached) {
    const bool pacingRequested = g_pacingDebugEnabled.load(std::memory_order_acquire);
    if (!surfaceAttached) {
        SyncTelemetryStateLocked(false, PreviewMode::kPassthroughOff, ActiveModeReason::kSurfaceDetached);
        return;
    }
    if (!pacingRequested) {
        SyncTelemetryStateLocked(true, PreviewMode::kPassthroughOff, ActiveModeReason::kDefaultOff);
        return;
    }
    if (g_touchActive.load(std::memory_order_acquire)) {
        SyncTelemetryStateLocked(true, PreviewMode::kPassthroughOff, ActiveModeReason::kTouchPreempted);
        return;
    }
    const int32_t milliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
    if (milliHz <= 0) {
        SyncTelemetryStateLocked(true, PreviewMode::kPassthroughOff,
                                 ActiveModeReason::kRefreshRateUnsupported);
        return;
    }
    SyncTelemetryStateLocked(true, PreviewMode::kRealFramePacing,
                             ActiveModeReason::kDebugSwitchEnabled);
}

void FlushPendingTimestampsAsUnknown() {
    auto &telemetry = GetPreviewTelemetry();
    const bool telemetryOn = telemetry.IsEnabled();
    for (auto &entry : g_pendingTimestamps) {
        if (!entry.active) {
            continue;
        }
        entry.active = false;
        if (telemetryOn) {
            entry.record.actual_present_monotonic_ns = kUnknownInt64;
            telemetry.OnPreviewRealFrameSubmitted(false);
            telemetry.RecordFrame(entry.record);
        }
    }
}

void PollPendingTimestamps() {
    if (!g_eglState.timestampsSupported || g_eglState.surface == EGL_NO_SURFACE ||
        !g_eglGetFrameTimestampsANDROID) {
        FlushPendingTimestampsAsUnknown();
        return;
    }
    auto &telemetry = GetPreviewTelemetry();
    const bool telemetryOn = telemetry.IsEnabled();
    const EGLint queryAttr = EGL_DISPLAY_PRESENT_TIME_ANDROID;

    for (auto &entry : g_pendingTimestamps) {
        if (!entry.active) {
            continue;
        }
        EGLnsecsANDROID presentNs = EGL_TIMESTAMP_INVALID_ANDROID;
        const EGLBoolean ok = g_eglGetFrameTimestampsANDROID(
                g_eglState.display, g_eglState.surface, entry.frameId, 1, &queryAttr, &presentNs);
        if (ok == EGL_TRUE && presentNs > 0) {
            entry.active = false;
            if (telemetryOn) {
                entry.record.actual_present_monotonic_ns = static_cast<int64_t>(presentNs);
                telemetry.OnPreviewRealFrameSubmitted(true);
                telemetry.RecordFrame(entry.record);
            }
            continue;
        }
        const bool stillPending = (ok == EGL_TRUE && presentNs == EGL_TIMESTAMP_PENDING_ANDROID);
        ++entry.retries;
        if (!stillPending || entry.retries >= kMaxTimestampPollRetries) {
            entry.active = false;
            if (telemetryOn) {
                entry.record.actual_present_monotonic_ns = kUnknownInt64;
                telemetry.OnPreviewRealFrameSubmitted(false);
                telemetry.RecordFrame(entry.record);
            }
        }
    }
}

bool EnqueuePendingTimestamp(EGLuint64KHR frameId, const PreviewFrameRecord &record) {
    for (auto &entry : g_pendingTimestamps) {
        if (!entry.active) {
            entry.active = true;
            entry.frameId = frameId;
            entry.retries = 0;
            entry.record = record;
            return true;
        }
    }
    auto &telemetry = GetPreviewTelemetry();
    if (telemetry.IsEnabled()) {
        g_pendingTimestamps[0].record.actual_present_monotonic_ns = kUnknownInt64;
        telemetry.OnPreviewRealFrameSubmitted(false);
        telemetry.RecordFrame(g_pendingTimestamps[0].record);
    }
    g_pendingTimestamps[0].active = true;
    g_pendingTimestamps[0].frameId = frameId;
    g_pendingTimestamps[0].retries = 0;
    g_pendingTimestamps[0].record = record;
    return true;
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

    const EGLint configAttribs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_BLUE_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_RED_SIZE, 8,
            EGL_NONE
    };
    EGLConfig config = nullptr;
    EGLint numConfigs = 0;
    if (eglChooseConfig(display, configAttribs, &config, 1, &numConfigs) == EGL_FALSE ||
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

    g_eglState.display = display;
    g_eglState.config = config;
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

    GLuint vShader = LoadShader(GL_VERTEX_SHADER, VERTEX_SHADER);
    GLuint fShader = LoadShader(GL_FRAGMENT_SHADER, FRAGMENT_SHADER);
    if (vShader == 0 || fShader == 0) {
        if (vShader != 0) glDeleteShader(vShader);
        if (fShader != 0) glDeleteShader(fShader);
        g_eglState.glInitFailed = true;
        return false;
    }

    GLuint program = glCreateProgram();
    if (program == 0) {
        glDeleteShader(vShader);
        glDeleteShader(fShader);
        g_eglState.glInitFailed = true;
        GetPreviewTelemetry().OnEglError();
        return false;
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
        LOGE("EnsureGlObjects: link failed: %s", infoLog);
        glDeleteProgram(program);
        g_eglState.glInitFailed = true;
        GetPreviewTelemetry().OnEglError();
        return false;
    }
    glUseProgram(program);

    GLuint textureId = 0;
    glGenTextures(1, &textureId);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, textureId);
    glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    g_eglState.program = program;
    g_eglState.textureId = textureId;
    return true;
}

void DetachWindow() {
    FlushPendingTimestampsAsUnknown();
    g_eglState.timestampsSupported = false;
    GetPreviewTelemetry().SetCapabilities(false, false, false);
    if (g_eglState.surface == EGL_NO_SURFACE) {
        return;
    }
    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(g_eglState.display, g_eglState.surface);
    g_eglState.surface = EGL_NO_SURFACE;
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
        const EGLint contextAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        g_eglState.context = eglCreateContext(
                g_eglState.display, g_eglState.config, EGL_NO_CONTEXT, contextAttribs);
        if (g_eglState.context == EGL_NO_CONTEXT) {
            LOGE("AttachWindow: eglCreateContext failed, error=0x%x", eglGetError());
            GetPreviewTelemetry().OnEglError();
            eglDestroySurface(g_eglState.display, surface);
            return false;
        }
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
    GetPreviewTelemetry().SetCapabilities(timestampsReady, false, false);

    if (!EnsureGlObjects()) {
        eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        return false;
    }

    EGLint width = 0;
    EGLint height = 0;
    eglQuerySurface(g_eglState.display, surface, EGL_WIDTH, &width);
    eglQuerySurface(g_eglState.display, surface, EGL_HEIGHT, &height);
    glViewport(0, 0, width, height);

    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    return true;
}

void DestroyEgl() {
    FlushPendingTimestampsAsUnknown();
    if (g_eglState.display == EGL_NO_DISPLAY) {
        return;
    }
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

bool MakeSurfaceCurrent(const char *caller) {
    if (eglMakeCurrent(g_eglState.display, g_eglState.surface, g_eglState.surface,
                       g_eglState.context) == EGL_FALSE) {
        LOGE("%s: eglMakeCurrent failed, error=0x%x", caller, eglGetError());
        GetPreviewTelemetry().OnEglError();
        return false;
    }
    return true;
}

void ReleaseCurrent() {
    eglMakeCurrent(g_eglState.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

RenderResult RenderPreview(AHardwareBuffer *hb, bool trackTelemetry, EGLuint64KHR *outFrameId) {
    RenderResult res{};
    if (outFrameId) {
        *outFrameId = 0;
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

    if (!MakeSurfaceCurrent("RenderPreview")) {
        res.dropReason = DropReason::kEglSurfaceUnavailable;
        res.eglError = static_cast<int32_t>(eglGetError());
        return res;
    }

    if (trackTelemetry && g_eglState.timestampsSupported) {
        PollPendingTimestamps();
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

    glClear(GL_COLOR_BUFFER_BIT);
    GLfloat vertices[] = {-1, 1, -1, -1, 1, 1, 1, -1};
    GLfloat texCoords[] = {0, 0, 0, 1, 1, 0, 1, 1};

    GLint posLoc = glGetAttribLocation(g_eglState.program, "vPosition");
    GLint texLoc = glGetAttribLocation(g_eglState.program, "vTexCoord");

    glEnableVertexAttribArray(posLoc);
    glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, vertices);
    glEnableVertexAttribArray(texLoc);
    glVertexAttribPointer(texLoc, 2, GL_FLOAT, GL_FALSE, 0, texCoords);

    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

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

    g_eglDestroyImageKHR(g_eglState.display, image);
    ReleaseCurrent();
    return res;
}

void RenderBlank() {
    if (g_eglState.surface == EGL_NO_SURFACE || !MakeSurfaceCurrent("RenderBlank")) {
        return;
    }

    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(g_eglState.display, g_eglState.surface);
    ReleaseCurrent();
}

void RenderLoop() {
    ANativeWindow *window = nullptr;
    auto &telemetry = GetPreviewTelemetry();

    // Render-thread-owned pure C++17 pacer (strictly disabled by default).
    RealFramePacer pacer(BuildCurrentPacerConfig());
    bool lastPacingEnabled = g_pacingDebugEnabled.load(std::memory_order_acquire);
    int32_t lastRefreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);

    while (g_renderThreadRunning.load(std::memory_order_acquire)) {
        const bool pacingEnabled = g_pacingDebugEnabled.load(std::memory_order_acquire);
        const int32_t refreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
        if (pacingEnabled != lastPacingEnabled || refreshMilliHz != lastRefreshMilliHz) {
            pacer.SetConfig(BuildCurrentPacerConfig());
            lastPacingEnabled = pacingEnabled;
            lastRefreshMilliHz = refreshMilliHz;
        }

        QueuedPreviewItem item{};
        QueuedPreviewItem droppedItem{};
        DropReason droppedReason = DropReason::kNone;
        CandidateFrameMeta presentedMeta{};
        bool notifyPacerPresented = false;
        ANativeWindow *nextWindow = nullptr;
        bool detach = false;
        bool blank = false;

        {
            std::unique_lock<std::mutex> lock(g_renderMutex);
            g_renderCv.wait(lock, [] {
                return !g_renderThreadRunning.load(std::memory_order_acquire) ||
                       !g_renderQueue.empty() || g_pendingWindow != nullptr || g_pendingDetach ||
                       g_pendingBlank;
            });

            if (!g_renderThreadRunning.load(std::memory_order_acquire)) {
                break;
            }

            // Re-sync pacer config after waking in case debug switch or refresh changed while idle.
            const bool wakePacing = g_pacingDebugEnabled.load(std::memory_order_acquire);
            const int32_t wakeRefresh = g_displayRefreshMilliHz.load(std::memory_order_acquire);
            if (wakePacing != lastPacingEnabled || wakeRefresh != lastRefreshMilliHz) {
                pacer.SetConfig(BuildCurrentPacerConfig());
                lastPacingEnabled = wakePacing;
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
            }
            if (blank) {
                pacer.Reset(ResetTrigger::kBlank, PreviewTelemetryCollector::MonotonicNowNs());
            }

            if (!detach && !nextWindow && !blank && !g_renderQueue.empty()) {
                if (!wakePacing) {
                    // Default OFF path: immediate latest-wins passthrough with zero pacing overhead.
                    item = g_renderQueue.front();
                    g_renderQueue.pop();
                    g_renderingImage = item.image;
                } else {
                    // P1 pacing path: peek metadata WITHOUT dequeuing AImage until presentation time.
                    const QueuedPreviewItem &front = g_renderQueue.front();
                    const int64_t nowNs = PreviewTelemetryCollector::MonotonicNowNs();
                    PacerInput input{};
                    input.now_monotonic_ns = nowNs;
                    input.last_vsync_monotonic_ns = kUnknownInt64;
                    input.next_vsync_monotonic_ns = kUnknownInt64;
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
                    SyncTelemetryStateLocked(g_hasPreview.load(std::memory_order_acquire),
                                             decision.effective_mode,
                                             decision.effective_reason);

                    if (decision.action == PacerAction::kPresentNow) {
                        item = g_renderQueue.front();
                        g_renderQueue.pop();
                        g_renderingImage = item.image;
                        item.record.target_deadline_monotonic_ns = decision.target_present_monotonic_ns;
                        presentedMeta = input.candidate;
                        notifyPacerPresented = true;
                    } else if (decision.action == PacerAction::kWaitUntilDeadline) {
                        // AImage remains in 1-slot queue so overwrite, drain, stop, blank,
                        // detach, generation change, or touch preempt cancels immediately.
                        const int64_t deltaNs = decision.wait_until_monotonic_ns - nowNs;
                        if (deltaNs > 0) {
                            const uint64_t observedRev = g_controlRevision;
                            const auto wakePoint = std::chrono::steady_clock::now() +
                                                   std::chrono::nanoseconds(deltaNs);
                            g_renderCv.wait_until(lock, wakePoint, [&] {
                                return g_controlRevision != observedRev ||
                                       !g_renderThreadRunning.load(std::memory_order_acquire);
                            });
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
            } else if (!g_renderQueue.empty() && !wakePacing) {
                item = g_renderQueue.front();
                g_renderQueue.pop();
                g_renderingImage = item.image;
            }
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

            const int64_t currentGen = g_displayGeneration.load(std::memory_order_acquire);
            const uint64_t currentSurfaceEpoch = g_surfaceEpoch.load(std::memory_order_acquire);
            DropReason staleReason = DropReason::kNone;
            if (item.hasRecord && currentGen > 0 && item.record.id.display_generation != currentGen) {
                staleReason = DropReason::kStaleGeneration;
            } else if (item.hasRecord && item.record.id.surface_epoch != currentSurfaceEpoch) {
                staleReason = DropReason::kStaleSurfaceEpoch;
            }

            if (staleReason != DropReason::kNone) {
                if (telemetryOn) {
                    item.record.drop_reason = staleReason;
                    telemetry.OnPreviewDropped(staleReason);
                    telemetry.RecordFrame(item.record);
                }
            } else {
                AHardwareBuffer *hb = nullptr;
                if (AImage_getHardwareBuffer(item.image, &hb) == AMEDIA_OK && hb) {
                    EGLuint64KHR frameId = 0;
                    const RenderResult res = RenderPreview(hb, telemetryOn, &frameId);
                    if (res.submitted && notifyPacerPresented) {
                        const int64_t presentedNs = (res.swapEndNs != kUnknownInt64)
                                ? res.swapEndNs
                                : PreviewTelemetryCollector::MonotonicNowNs();
                        pacer.NotifyPresented(presentedMeta, presentedNs);
                    }
                    if (telemetryOn) {
                        item.record.swap_start_monotonic_ns = res.swapStartNs;
                        item.record.swap_end_monotonic_ns = res.swapEndNs;
                        item.record.egl_error = res.eglError;
                        if (res.submitted) {
                            if (g_eglState.timestampsSupported && frameId != 0) {
                                EnqueuePendingTimestamp(frameId, item.record);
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

            ReleasePreviewImage(item.image);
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
    g_renderCv.notify_all();
}

void ShutdownPreview(JNIEnv *env) {
    std::lock_guard<std::mutex> lock(g_previewMutex);
    g_hasPreview.store(false, std::memory_order_release);
    g_surfaceEpoch.fetch_add(1, std::memory_order_acq_rel);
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
    const bool pacingOn = g_pacingDebugEnabled.load(std::memory_order_acquire);

    QueuedPreviewItem incoming{};
    incoming.image = image;
    incoming.hasRecord = true;
    incoming.record = record;
    incoming.record.id.run_id = g_runId.load(std::memory_order_acquire);
    incoming.record.id.surface_epoch = g_surfaceEpoch.load(std::memory_order_acquire);
    incoming.record.id.mode_epoch = g_modeEpoch.load(std::memory_order_acquire);
    if (telemetryOn || pacingOn) {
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

void SetPreviewPacingDebugEnabled(bool enabled) {
    const bool prev = g_pacingDebugEnabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled) {
        g_modeEpoch.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::lock_guard<std::mutex> lock(g_renderMutex);
        ++g_controlRevision;
        SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
    }
    g_renderCv.notify_all();
}

bool IsPreviewPacingDebugEnabled() {
    return g_pacingDebugEnabled.load(std::memory_order_acquire);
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
