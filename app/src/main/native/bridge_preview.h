#ifndef BRIDGE_PREVIEW_H
#define BRIDGE_PREVIEW_H

#include "bridge_internal.h"
#include "preview_contract.h"

#include <media/NdkImage.h>

#include <cstdint>
#include <string>

void SetPreviewSurface(JNIEnv *env, jobject jSurface);
void SetPreviewMinIntervalMs(int32_t intervalMs);
void ShutdownPreview(JNIEnv *env);
bool IsPreviewEnabled();
bool DispatchPreview(AImage *image);
bool DispatchPreview(AImage *image, const petit::preview::PreviewFrameRecord &record);
bool DrainPreviewQueue(int timeoutMs);
void BlankPreview(int64_t expectedFrameCount);

// P0 observation and P1-P4 control entrypoints (all default OFF).
void SetPreviewRunId(uint64_t runId);
void NotifyPreviewDisplayGenerationChanged(int64_t generation);
void SetPreviewTelemetryDebugEnabled(bool enabled);
bool IsPreviewTelemetryDebugEnabled();
std::string ExportPreviewTelemetrySummaryJson();
void ResetPreviewTelemetry();
void SetPreviewPacingDebugEnabled(bool enabled);
bool IsPreviewPacingDebugEnabled();
void SetPreviewSmoothnessMode(int32_t mode);
int32_t GetPreviewSmoothnessMode();
void SetPreviewGuardState(bool thermalThrottle, bool thermalCritical, bool pipOrHidden, bool staleGuardBlocked);
std::string GetPreviewStatusJson();
void NotifyPreviewTouchActive(bool active);
void SetPreviewDisplayRefreshRateHz(float refreshHz);

#endif // BRIDGE_PREVIEW_H
