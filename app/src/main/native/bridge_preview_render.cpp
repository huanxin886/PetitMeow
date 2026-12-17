#include "bridge_preview_internal.h"

namespace preview_internal {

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
            if (!fboReady) {
                g_memcShaderFailedAtomic.store(true, std::memory_order_release);
            }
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
                g_eglState.memcPipeline.InvalidateFlowCache();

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
    g_eglState.memcPipeline.InvalidateFlowCache();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    eglSwapBuffers(g_eglState.display, g_eglState.surface);
    ReleaseCurrent();
}

bool RenderSyntheticMidpoint(const InterpolationConfig &cfg,
                             float alpha,
                             bool reuseCachedFlow) {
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
        g_memcShaderFailedAtomic.store(true, std::memory_order_release);
        ReleaseCurrent();
        return false;
    }

    // 生产态 6ms GPU 预算熔断必须独立于 P0 遥测开关，且与实帧查询槽彻底分离
    bool timerStarted = false;
    int activeTimerSlot = g_eglState.memcTimerCursor;
    if (g_eglState.gpuTimerSupported) {
        const int readSlot = 1 - activeTimerSlot;
        if (g_eglState.memcTimerInFlight[readSlot]) {
            GLint available = GL_FALSE;
            g_glGetQueryObjectivEXT(g_eglState.memcTimerQueries[readSlot],
                                    GL_QUERY_RESULT_AVAILABLE_EXT, &available);
            if (available == GL_TRUE) {
                GLint disjoint = GL_FALSE;
                glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
                if (disjoint == GL_TRUE) {
                    ++g_eglState.gpuTimerDisjointCount;
                    g_eglState.lastMemcGpuTimeNs = kUnknownInt64;
                } else {
                    GLuint64 elapsedNs = 0;
                    g_glGetQueryObjectui64vEXT(g_eglState.memcTimerQueries[readSlot],
                                               GL_QUERY_RESULT_EXT, &elapsedNs);
                    g_eglState.lastMemcGpuTimeNs = static_cast<int64_t>(elapsedNs);
                }
                g_eglState.memcTimerInFlight[readSlot] = false;
            }
        }
        if (!g_eglState.memcTimerInFlight[activeTimerSlot]) {
            g_glBeginQueryEXT(GL_TIME_ELAPSED_EXT, g_eglState.memcTimerQueries[activeTimerSlot]);
            timerStarted = true;
        }
    }

    const bool rendered = g_eglState.memcPipeline.RenderMidpoint(
            g_eglState.historyTex[prevSlot],
            g_eglState.historyTex[currSlot],
            g_eglState.surfaceWidth,
            g_eglState.surfaceHeight,
            cfg.scene_cut_sad_threshold,
            cfg.min_confidence_threshold,
            alpha,
            reuseCachedFlow);

    if (timerStarted) {
        g_glEndQueryEXT(GL_TIME_ELAPSED_EXT);
        g_eglState.memcTimerInFlight[activeTimerSlot] = true;
        g_eglState.memcTimerCursor = 1 - activeTimerSlot;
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


}  // namespace preview_internal
