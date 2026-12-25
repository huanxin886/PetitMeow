#include "bridge_preview_internal.h"

namespace preview_internal {

void RenderLoop() {
    ANativeWindow *window = nullptr;
    auto &telemetry = GetPreviewTelemetry();

    // Render-thread-owned pure C++17 pacer, interpolator, and clock-domain calibrator (default OFF).
    RealFramePacer pacer(BuildCurrentPacerConfig());
    InterpolationScheduler interpolator;
    SourceClockDomainCalibrator clockCalibrator;
    int32_t lastRequestedMode = g_requestedMode.load(std::memory_order_acquire);
    int32_t lastRefreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
    std::chrono::steady_clock::time_point lastPresentedSteady{};
    bool hasLastPresented = false;

    while (g_renderThreadRunning.load(std::memory_order_acquire)) {
        const int32_t requestedModeRaw = g_requestedMode.load(std::memory_order_acquire);
        const int32_t refreshMilliHz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
        if (requestedModeRaw != lastRequestedMode || refreshMilliHz != lastRefreshMilliHz) {
            pacer.SetConfig(BuildCurrentPacerConfig());
            if (requestedModeRaw != lastRequestedMode) {
                interpolator.Reset();
                interpolator.ClearGpuBudgetTrip();
                g_gpuBudgetTrippedAtomic.store(false, std::memory_order_release);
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
        float emitAlpha = 0.5f;
        bool emitReuseFlow = false;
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
                in.display_refresh_milli_hz = g_displayRefreshMilliHz.load(std::memory_order_acquire);
                return in;
            };

            auto resolveEffectiveWithBudget = [&](PreviewMode reqMode, int32_t refreshMHz) {
                if (interpolator.IsGpuBudgetExceeded()) {
                    g_gpuBudgetTrippedAtomic.store(true, std::memory_order_release);
                }
                return ResolveCurrentGuardedMode(
                        reqMode,
                        g_hasPreview.load(std::memory_order_acquire),
                        refreshMHz);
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
                    emitAlpha = preDec.alpha;
                    emitReuseFlow = preDec.reuse_cached_flow;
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
                            emitAlpha = postDec.alpha;
                            emitReuseFlow = postDec.reuse_cached_flow;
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
                hasLastPresented = false;
            }
            if (blank) {
                pacer.Reset(ResetTrigger::kBlank, PreviewTelemetryCollector::MonotonicNowNs());
                interpolator.Reset();
                clockCalibrator.Reset();
                hasLastPresented = false;
            }

            const bool frontIsStaticRedraw =
                    !g_renderQueue.empty() &&
                    g_renderQueue.front().image == nullptr &&
                    g_renderQueue.front().borrowedHb != nullptr;

            if (frontIsStaticRedraw && !blank) {
                // Surface 新挂接补画静止帧：不进 MEMC 历史池与节拍等待，直接紧随 AttachWindow 渲染
                item = g_renderQueue.front();
                g_renderQueue.pop();
            } else if (!detach && !nextWindow && !blank && !g_renderQueue.empty()) {
                // 只要当前有效模式退出历史帧路径（含温控/GPU预算/Shader失败降级至 kRealFramePacing），立即失效旧历史对防恢复时残影
                const bool keepHistory =
                        (IsOpticalFlowMode(guarded.effective_mode) ||
                         guarded.effective_mode == PreviewMode::kTransparentCopy);
                if (!keepHistory && g_eglState.historyPool.HasCurrentFrame()) {
                    g_eglState.historyPool.InvalidateHistory();
                    interpolator.Reset();
                }
                if (!wakeEnhanced) {
                    // PiP 小窗限频（>16ms）仅作用于直通态，避免干扰 60/120fps 平滑/MEMC 路径
                    const int32_t minIntervalMs = g_previewMinIntervalMs.load(std::memory_order_acquire);
                    if (minIntervalMs > 16 && hasLastPresented) {
                        const auto nextAllowed = lastPresentedSteady + std::chrono::milliseconds(minIntervalMs);
                        if (std::chrono::steady_clock::now() < nextAllowed) {
                            g_renderCv.wait_until(lock, nextAllowed, [&] {
                                return !g_renderThreadRunning.load(std::memory_order_acquire) ||
                                       g_pendingWindow != nullptr ||
                                       g_pendingDetach ||
                                       g_pendingBlank ||
                                       g_previewMinIntervalMs.load(std::memory_order_acquire) != minIntervalMs ||
                                       CurrentRequestedMode() != wakeRequested;
                            });
                            continue;
                        }
                    }
                    // Default OFF or guard-preempted passthrough: immediate latest-wins, zero wait.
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
            if (RenderSyntheticMidpoint(interpolator.GetConfig(), emitAlpha, emitReuseFlow)) {
                const int64_t synthNowNs = PreviewTelemetryCollector::MonotonicNowNs();
                interpolator.OnSyntheticFrameEmitted(synthNowNs);
                // 消费后立即清零，防止查询未就绪时重复累加旧样本导致误熔断
                const int64_t memcGpuNs = g_eglState.lastMemcGpuTimeNs;
                g_eglState.lastMemcGpuTimeNs = kUnknownInt64;
                if (g_eglState.gpuTimerSupported && memcGpuNs > 0) {
                    if (interpolator.ObserveGpuTimeNs(memcGpuNs)) {
                        g_gpuBudgetTrippedAtomic.store(true, std::memory_order_release);
                        g_eglState.historyPool.InvalidateHistory();
                        interpolator.Reset();
                        std::lock_guard<std::mutex> lock(g_renderMutex);
                        SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
                    }
                }
                if (telemetryOn) {
                    telemetry.OnPreviewSyntheticFrameSubmitted(false);
                }
            } else {
                // MEMC 初始化或交换失败：中止本帧对剩余子帧（不计入成功补帧计数），若着色器失败则清空历史池
                interpolator.AbortCurrentPair();
                g_eglState.memcPipeline.InvalidateFlowCache();
                if (g_memcShaderFailedAtomic.load(std::memory_order_acquire)) {
                    g_eglState.historyPool.InvalidateHistory();
                    interpolator.Reset();
                    std::lock_guard<std::mutex> lock(g_renderMutex);
                    SyncTelemetryDefaultLocked(g_hasPreview.load(std::memory_order_acquire));
                }
            }
            continue;
        }

        if (droppedItem.image || droppedItem.borrowedHb) {
            if (telemetry.IsEnabled() && droppedItem.hasRecord) {
                droppedItem.record.drop_reason = droppedReason;
                telemetry.OnPreviewDropped(droppedReason);
                telemetry.RecordFrame(droppedItem.record);
            }
            ReleaseQueuedPreviewItem(droppedItem);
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
                             IsOpticalFlowMode(effectiveNow));
                    EGLuint64KHR frameId = 0;
                    const RenderResult res = RenderPreview(
                            item.image, hb, useHistoryCopy, item.record,
                            telemetryOn, &frameId, &imageAlreadyReleased);
                    if (res.submitted) {
                        lastPresentedSteady = std::chrono::steady_clock::now();
                        hasLastPresented = true;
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
        } else if (item.borrowedHb) {
            const RenderResult res = RenderPreview(
                    nullptr, item.borrowedHb, /*useHistoryCopy=*/false,
                    item.record, /*trackTelemetry=*/false, nullptr, nullptr);
            if (res.submitted) {
                lastPresentedSteady = std::chrono::steady_clock::now();
                hasLastPresented = true;
            }
            ReleaseQueuedPreviewItem(item);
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


}  // namespace preview_internal
