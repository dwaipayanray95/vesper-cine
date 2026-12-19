// Host-only fake implementation of the AHardwareBuffer_* functions used by
// VulkanEngine when linked against test/native/android_stubs on Linux.
// The host GPU test uses the staging-buffer fallback (lavapipe does not expose
// VK_ANDROID_external_memory_android_hardware_buffer), so this only satisfies
// the linker and handles any accidental direct call safely.
#include "android/hardware_buffer.h"

#include <cstdlib>
#include <cstring>

struct AHardwareBuffer {
    void* data = nullptr;
    size_t size = 0;
};

extern "C" {

int AHardwareBuffer_allocate(const AHardwareBuffer_Desc* desc, AHardwareBuffer** outBuffer) {
    if (!desc || !outBuffer || desc->format != AHARDWAREBUFFER_FORMAT_BLOB) return -1;
    const size_t bytes = static_cast<size_t>(desc->width) * (desc->height ? desc->height : 1);
    if (bytes == 0) return -1;
    auto* buf = static_cast<AHardwareBuffer*>(std::calloc(1, sizeof(AHardwareBuffer)));
    if (!buf) return -1;
    buf->data = std::calloc(1, bytes);
    if (!buf->data) {
        std::free(buf);
        return -1;
    }
    buf->size = bytes;
    *outBuffer = buf;
    return 0;
}

void AHardwareBuffer_release(AHardwareBuffer* buffer) {
    if (!buffer) return;
    std::free(buffer->data);
    std::free(buffer);
}

int AHardwareBuffer_lock(AHardwareBuffer* buffer, uint64_t, int32_t, const ARect*, void** outVirtualAddress) {
    if (!buffer || !outVirtualAddress) return -1;
    *outVirtualAddress = buffer->data;
    return 0;
}

int AHardwareBuffer_unlock(AHardwareBuffer* buffer, int32_t*) {
    return buffer ? 0 : -1;
}

} // extern "C"
