#ifndef BRIDGE_CAPTURE_H
#define BRIDGE_CAPTURE_H

#include "bridge_internal.h"

#include <cstdint>
#include <string>

jobject SetupNativeCapturer(JNIEnv *env, int width, int height);
void ReleaseNativeCapturer();

// 绑定/作废当前采集器对应的 displayGeneration；切换代次时同步作废旧缓存帧
void SetCaptureDisplayGeneration(int64_t generation);
int64_t GetCaptureDisplayGeneration();

// 采集收尾停在哪一步，没在收尾返回空串；卡死诊断用，不加锁
std::string DescribeReleaseStage();

#endif // BRIDGE_CAPTURE_H
