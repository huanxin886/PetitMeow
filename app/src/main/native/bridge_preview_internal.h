#pragma once

#include "bridge_preview.h"

#include "bridge_frame_buffer.h"
#include "bridge_preview_memc.h"
#include "bridge_preview_vsync.h"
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

namespace preview_internal {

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

extern PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC g_eglGetNativeClientBufferANDROID;
extern PFNEGLCREATEIMAGEKHRPROC g_eglCreateImageKHR;
extern PFNEGLDESTROYIMAGEKHRPROC g_eglDestroyImageKHR;
extern PFNGLEGLIMAGETARGETTEXTURE2DOESPROC g_glEGLImageTargetTexture2DOES;
extern PFNEGLCREATESYNCKHRPROC g_eglCreateSyncKHR;
extern PFNEGLDESTROYSYNCKHRPROC g_eglDestroySyncKHR;
extern PFNEGLDUPNATIVEFENCEFDANDROIDPROC g_eglDupNativeFenceFDANDROID;
extern AImageDeleteAsyncFn g_aImageDeleteAsync;
extern GetNextFrameIdAndroidFn g_eglGetNextFrameIdANDROID;
extern GetFrameTimestampsAndroidFn g_eglGetFrameTimestampsANDROID;
extern GlGenQueriesExtFn g_glGenQueriesEXT;
extern GlDeleteQueriesExtFn g_glDeleteQueriesEXT;
extern GlBeginQueryExtFn g_glBeginQueryEXT;
extern GlEndQueryExtFn g_glEndQueryEXT;
extern GlGetQueryObjectivExtFn g_glGetQueryObjectivEXT;
extern GlGetQueryObjectui64vExtFn g_glGetQueryObjectui64vEXT;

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
    // 独立于 P0 遥测的 MEMC 合成帧 GPU 预算计时槽，避免与实帧串槽或被关闭遥测屏蔽
    GLuint memcTimerQueries[2] = {0, 0};
    bool memcTimerInFlight[2] = {false, false};
    int memcTimerCursor = 0;
    int64_t lastMemcGpuTimeNs = kUnknownInt64;
    uint64_t gpuTimerDisjointCount = 0;
    bool glInitFailed = false;
};

struct QueuedPreviewItem {
    AImage *image = nullptr;
    // 仅在 Surface 新挂接补画静止画面时持有（image == nullptr）；消费或丢弃时必须 AHardwareBuffer_release
    AHardwareBuffer *borrowedHb = nullptr;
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

extern std::mutex g_previewMutex;
extern std::atomic<bool> g_hasPreview;
extern std::atomic<int32_t> g_previewMinIntervalMs;

extern std::atomic<uint64_t> g_runId;
extern std::atomic<int64_t> g_displayGeneration;
extern std::atomic<uint64_t> g_surfaceEpoch;
extern std::atomic<uint64_t> g_modeEpoch;
extern std::atomic<int32_t> g_requestedMode;
extern std::atomic<int32_t> g_effectiveMode;
extern std::atomic<int32_t> g_effectiveReason;
extern std::atomic<bool> g_touchActive;
extern std::atomic<bool> g_guardThermalThrottle;
extern std::atomic<bool> g_guardThermalCritical;
extern std::atomic<bool> g_guardPipOrHidden;
extern std::atomic<bool> g_guardStaleBlocked;
extern std::atomic<int32_t> g_displayRefreshMilliHz;
extern std::atomic<bool> g_sourceDomainCalibrated;
extern std::atomic<bool> g_gpuTimerSupportedAtomic;
extern std::atomic<bool> g_gles3ActiveAtomic;
extern std::atomic<bool> g_memcShaderFailedAtomic;
extern std::atomic<bool> g_gpuBudgetTrippedAtomic;
extern std::atomic<bool> g_nativeFenceSupportedAtomic;
extern std::atomic<bool> g_colorBufferFloatAtomic;
extern std::atomic<bool> g_historyPoolAllocatedAtomic;
extern std::atomic<bool> g_vsyncWaitActive;
extern std::atomic<uint64_t> g_vsyncTickSeq;

extern EGLState g_eglState;
extern PendingPresentQueue g_pendingPresentQueue;
extern std::thread g_renderThread;
extern std::queue<QueuedPreviewItem> g_renderQueue;
extern std::mutex g_renderMutex;
extern std::condition_variable g_renderCv;
extern uint64_t g_controlRevision;
extern std::atomic<bool> g_renderThreadRunning;
extern ANativeWindow *g_pendingWindow;
extern bool g_pendingDetach;
extern bool g_pendingBlank;
extern AImage *g_renderingImage;
extern std::condition_variable g_renderDoneCv;
extern PreviewVsyncMonitor g_vsyncMonitor;

// State & policy helpers (bridge_preview.cpp)
FrameIdentity CurrentActiveEpoch();
PreviewMode CurrentRequestedMode();
PreviewGuardState CurrentGuardState();
GuardedModeResult ResolveCurrentGuardedMode(PreviewMode reqMode, bool surfaceAttached, int32_t refreshMHz);
PacerConfig BuildCurrentPacerConfig();
void SyncTelemetryStateLocked(bool surfaceAttached, PreviewMode effectiveMode, ActiveModeReason effectiveReason);
void SyncTelemetryDefaultLocked(bool surfaceAttached);
void DrainPreviewQueueLocked(DropReason reason);
void ReleaseQueuedPreviewItem(QueuedPreviewItem &item);

// EGL / GL lifecycle & timestamps (bridge_preview_egl.cpp)
bool HasExtension(const char *extensions, const char *target);
void FlushPendingTimestampsAsUnknown();
void PollPendingTimestamps();
void EnqueuePendingTimestamp(EGLuint64KHR frameId, uint64_t sessionEpoch, const PreviewFrameRecord &record);
bool EnsureEglDisplay();
void ReleaseHistoryFboGlObjects();
void ReleaseHistoryFbos();
bool EnsureHistoryFbos(int32_t width, int32_t height);
bool EnsureGlObjects();
void DetachWindow();
bool AttachWindow(ANativeWindow *window);
void DestroyEgl();
bool MakeSurfaceCurrent(const char *caller, EGLint *outError = nullptr);
void ReleaseCurrent();

// Frame rendering (bridge_preview_render.cpp)
void ReleasePreviewImage(AImage *image);
void ReleasePreviewImageAsync(AImage *image, int fenceFd, bool hadFboCopy);
void DrawTexturedQuad(GLuint program, GLenum texTarget, GLuint texId, const GLfloat texCoords[8]);
RenderResult RenderPreview(AImage *rawImage, AHardwareBuffer *hb, bool useHistoryCopy,
                           const PreviewFrameRecord &record, bool trackTelemetry,
                           EGLuint64KHR *outFrameId, bool *outImageReleased);
void RenderBlank();
bool RenderSyntheticMidpoint(const InterpolationConfig &cfg,
                             float alpha = 0.5f,
                             bool reuseCachedFlow = false);

// Render thread loop (bridge_preview_loop.cpp)
void RenderLoop();

}  // namespace preview_internal
