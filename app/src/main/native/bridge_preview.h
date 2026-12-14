#ifndef BRIDGE_PREVIEW_H
#define BRIDGE_PREVIEW_H

#include "bridge_internal.h"
#include "preview_contract.h"

#include <media/NdkImage.h>

#include <cstdint>
#include <string>

void SetPreviewSurface(JNIEnv *env, jobject jSurface);
void ShutdownPreview(JNIEnv *env);
bool IsPreviewEnabled();
bool DispatchPreview(AImage *image);
bool DispatchPreview(AImage *image, const petit::preview::PreviewFrameRecord &record);
bool DrainPreviewQueue(int timeoutMs);
void BlankPreview(int64_t expectedFrameCount);

// P0 observation and P1 debug-gated control entrypoints (all default OFF).
void SetPreviewRunId(uint64_t runId);
void NotifyPreviewDisplayGenerationChanged(int64_t generation);
void SetPreviewTelemetryDebugEnabled(bool enabled);
bool IsPreviewTelemetryDebugEnabled();
std::string ExportPreviewTelemetrySummaryJson();
void ResetPreviewTelemetry();
void SetPreviewPacingDebugEnabled(bool enabled);
bool IsPreviewPacingDebugEnabled();
void NotifyPreviewTouchActive(bool active);
void SetPreviewDisplayRefreshRateHz(float refreshHz);

#endif // BRIDGE_PREVIEW_H
