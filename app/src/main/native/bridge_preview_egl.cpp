#include "bridge_preview_internal.h"

namespace preview_internal {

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

void ReleaseHistoryFboGlObjects() {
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
}

void ReleaseHistoryFbos() {
    ReleaseHistoryFboGlObjects();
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

    // 仅回收旧 GL 纹理/FBO，不清空刚刚由 BeginFrameCopy 写入的 historyPool 逻辑元数据（防首帧误丢）
    ReleaseHistoryFboGlObjects();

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
            g_glGenQueriesEXT(2, g_eglState.memcTimerQueries);
            gpuTimerReady = (g_eglState.gpuTimerQueries[0] != 0 && g_eglState.gpuTimerQueries[1] != 0 &&
                             g_eglState.memcTimerQueries[0] != 0 && g_eglState.memcTimerQueries[1] != 0);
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
    g_eglState.memcTimerInFlight[0] = false;
    g_eglState.memcTimerInFlight[1] = false;
    g_eglState.lastMemcGpuTimeNs = kUnknownInt64;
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
        eglDestroySurface(g_eglState.display, surface);
        g_eglState.surface = EGL_NO_SURFACE;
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
            g_memcShaderFailedAtomic.store(false, std::memory_order_release);
            if (g_eglState.gpuTimerSupported && g_glDeleteQueriesEXT) {
                g_glDeleteQueriesEXT(2, g_eglState.gpuTimerQueries);
                g_glDeleteQueriesEXT(2, g_eglState.memcTimerQueries);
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

bool MakeSurfaceCurrent(const char *caller, EGLint *outError) {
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


}  // namespace preview_internal
