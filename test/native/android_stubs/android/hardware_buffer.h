// Minimal host stand-in for <android/hardware_buffer.h>, verified against
// NDK 28.2.13676358 sysroot/usr/include/android/hardware_buffer.h.
// ARect and forward-declared AHardwareBuffer come from native_window.h.
#pragma once
#include "native_window.h"
#include <cstdint>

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

enum {
    AHARDWAREBUFFER_FORMAT_BLOB = 0x21,
};

enum : uint64_t {
    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN = 3ULL,
    AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN = 3ULL << 4,
    AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER = 1ULL << 24,
};

extern "C" {
int AHardwareBuffer_allocate(const AHardwareBuffer_Desc* desc, AHardwareBuffer** outBuffer);
void AHardwareBuffer_release(AHardwareBuffer* buffer);
int AHardwareBuffer_lock(AHardwareBuffer* buffer, uint64_t usage, int32_t fence, const ARect* rect, void** outVirtualAddress);
int AHardwareBuffer_unlock(AHardwareBuffer* buffer, int32_t* fence);
}
