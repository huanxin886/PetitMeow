#pragma once

#include <cstdint>
#include <cstdlib>

// 供 MinGW/Windows 主机单测编译 bridge_frame_buffer.cpp 使用的最小 AHardwareBuffer 桩接口。
#if defined(_WIN32)
// 主机单测中 bridge_frame_buffer.cpp 会用标准 free() 释放 posix_memalign 分配的内存，
// 因此在 Windows 下使用标准 malloc（16 字节对齐，标量路径安全）以与 free() 严格配对。
inline int posix_memalign(void** memptr, size_t, size_t size) {
    void* p = std::malloc(size);
    if (!p) return 12;
    *memptr = p;
    return 0;
}
#endif

struct AHardwareBuffer;

struct AHardwareBuffer_Desc {
    uint32_t width;
    uint32_t height;
    uint32_t layers;
    uint32_t format;
    uint64_t usage;
    uint32_t stride;
    uint32_t rfu0;
    uint64_t rfu1;
};

struct ARect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

#define AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN (1ULL << 1)

void AHardwareBuffer_acquire(AHardwareBuffer* buffer);
void AHardwareBuffer_release(AHardwareBuffer* buffer);
void AHardwareBuffer_describe(const AHardwareBuffer* buffer, AHardwareBuffer_Desc* outDesc);
int AHardwareBuffer_lock(AHardwareBuffer* buffer, uint64_t usage, int32_t fence,
                         const ARect* rect, void** outVirtualAddress);
int AHardwareBuffer_unlock(AHardwareBuffer* buffer, int32_t* fence);
