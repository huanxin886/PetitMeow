#ifndef BRIDGE_FRAME_BUFFER_H
#define BRIDGE_FRAME_BUFFER_H

#include "bridge_internal.h"

#include <android/hardware_buffer.h>

#include <cstdint>
#include <string>

typedef enum {
    FRAME_STATE_FREE = 0,
    FRAME_STATE_WRITING = 2
} FrameBufferState;

#define FRAME_BUFFER_COUNT 3

typedef struct {
    uint8_t *bgr_data;
    size_t bgr_size;
    int64_t frame_count;
    int64_t display_generation;
    int64_t monotonic_ns;
    bool is_blank_seeded;
    int width;
    int height;
    int index;
} FrameBuffer;

// 原生帧健康快照（与 JNI 12 元组协议严格对齐，同一把锁内快照防撕裂读）
struct NativeFrameHealthSnapshot {
    int64_t produced_frame_seq = 0;
    int64_t last_new_frame_monotonic_ms = 0;
    // 无真实生产帧或仅初始黑帧时固定为 -1（映射到上层 null，绝不写 0 伪装新帧）
    int64_t frame_age_ms = -1;
    int64_t buffer_read_count = 0;
    int64_t display_generation = 0;
    int32_t width = 0;
    int32_t height = 0;
    uint8_t luma_min = 0;
    uint8_t luma_max = 0;
    uint8_t luma_mean = 0;
    bool is_solid_white = false;
    bool is_solid_black = false;
    bool is_blank_seeded = true;
    uint64_t content_hash = 0;
};

static constexpr int64_t FRAME_HEALTH_FLAG_SOLID_WHITE = 1LL << 0;
static constexpr int64_t FRAME_HEALTH_FLAG_SOLID_BLACK = 1LL << 1;
static constexpr int64_t FRAME_HEALTH_FLAG_BLANK_SEEDED = 1LL << 2;

void InitFrameBuffers(int width, int height);
void ReleaseFrameBuffers();
std::string DescribeFrameBufferRelease();
bool WriteHardwareBufferToFrame(AHardwareBuffer *buffer);
// 采集回调统一入口：始终原子递增帧计数与健康时间；默认惰性持有最新 AHardwareBuffer，仅在按需消费时转码
bool OnCapturedHardwareBuffer(AHardwareBuffer *buffer);
// 切换是否每帧即时转码 BGR24（默认 false，全场景走 Pull-on-Demand 惰性兑现）；从 false 切回 true 时立即兑现最新保留帧
void SetBgrConsumerActive(bool active);
bool IsBgrConsumerActive();
// 若存在未兑现的最新 AHardwareBuffer，则在锁内执行一次 BGR24 转码（不重复递增帧计数）
bool MaterializeDeferredHardwareBuffer();
// 主动释放尚未兑现的 AHardwareBuffer 引用（如采集器销毁前），防泄漏与悬挂引用
void ClearDeferredHardwareBuffer();
// 增持并返回最近一帧有效采集的 AHardwareBuffer（供新预览 Surface 挂载时补画静止画面）；调用方负责 AHardwareBuffer_release
AHardwareBuffer *AcquireLatestPreviewHardwareBuffer();
jobject CreateFrameBufferBitmap(JNIEnv *env);
int64_t GetFrameCount();

// 校验帧缓冲维度合法且无 32 位 RGBA/BGR 乘法溢出
bool IsValidFrameDimensions(int width, int height);

// 切换显示代次：同步作废旧代次缓存帧并重置生产帧号与帧龄
void SetFrameBufferDisplayGeneration(int64_t generation);
int64_t GetFrameBufferDisplayGeneration();

// 同锁原子快照全部帧健康指标，frame_age_ms 在 C++ 侧用 CLOCK_MONOTONIC 同域计算
BRIDGE_API NativeFrameHealthSnapshot GetFrameHealthSnapshot();

// 按约定顺序填充 12 元素 long 数组，供 bridge.cpp JNI 桥接直接返回
void FillFrameHealthMetrics12(int64_t out12[12]);

// 把当前帧换成黑帧，换了才返回 true。截图照常成功，尺寸不变
// expectedFrameCount 为调用方判定时读到的帧计数，对不上就不换
bool BlankFrame(int64_t expectedFrameCount);

#endif // BRIDGE_FRAME_BUFFER_H
