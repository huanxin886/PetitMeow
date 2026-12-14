#ifndef BRIDGE_CAPTURE_H
#define BRIDGE_CAPTURE_H

#include "bridge_internal.h"

#include <cstdint>
#include <string>

jobject SetupNativeCapturer(JNIEnv *env, int width, int height);
void ReleaseNativeCapturer();

void SetCaptureDisplayGeneration(int64_t generation);
int64_t GetCaptureDisplayGeneration();

std::string DescribeReleaseStage();

#endif // BRIDGE_CAPTURE_H
