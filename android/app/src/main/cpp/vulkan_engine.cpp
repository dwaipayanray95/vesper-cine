#include "vulkan_engine.h"
#include "sensor_calib.h"
#include "shaders/unpack_spv.h"
#include "shaders/render_spv.h"
#include "shaders/clean_spv.h"
#include "shaders/align_spv.h"
#include "shaders/green_fp16_spv.h"
#include "shaders/green_rgba_fp16_spv.h"
#include "shaders/green_spv.h"
#include "shaders/green_rgba_spv.h"
#include "shaders/green_fp16_probe1_spv.h"
#include "shaders/green_fp16_probe2_spv.h"
#include "shaders/green_fp16_exact_spv.h"
#include "shaders/npu_pack_spv.h"
#include "shaders/npu_unpack_spv.h"
#include "shaders/ai_pack_spv.h"
#include "shaders/ai_apply_spv.h"
#include "shaders/ai_corr_spv.h"
#include "shaders/ai_fix_spv.h"
#include <android/hardware_buffer.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <chrono>
#include <cstring>

namespace vesper {

namespace {

using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

constexpr uint64_t kFenceTimeoutNs = 250'000'000; // a frame this late is dropped, not waited for

VkShaderModule makeModule(VkDevice dev, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = bytes;
    info.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(dev, &info, nullptr, &m);
    return m;
}

VkImageMemoryBarrier imageBarrier(VkImage img, VkAccessFlags src, VkAccessFlags dst,
                                  VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

bool hasExtension(const std::vector<VkExtensionProperties>& list, const char* name) {
    for (const auto& e : list) if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Setup / teardown
// ---------------------------------------------------------------------------

bool VulkanEngine::initialize() {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (initialized_) return true;
    // A failed attempt leaves half-built objects behind (a retry would leak a second instance and
    // device): do not retry, the failure is final for this process.
    if (initFailed_) return false;
    if (!createInstanceAndDevice() || !createPipelines()) {
        VK_LOGE("Vulkan initialisation failed");
        initFailed_ = true;
        return false;
    }
    initialized_ = true;
    VK_LOGI("Vulkan engine ready (queue family %u, graphics=%d, swapchain=%d)",
            queueFamily_, queueHasGraphics_, haveSwapchainExt_);
    return true;
}

bool VulkanEngine::createInstanceAndDevice() {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> instExts(n);
    vkEnumerateInstanceExtensionProperties(nullptr, &n, instExts.data());
    std::vector<const char*> enabled;
    haveSurfaceExt_ = hasExtension(instExts, VK_KHR_SURFACE_EXTENSION_NAME) &&
                      hasExtension(instExts, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    if (haveSurfaceExt_) {
        enabled.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        enabled.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Vesper Cine";
    app.pEngineName = "Vesper Engine";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    ici.ppEnabledExtensionNames = enabled.data();
    if (vkCreateInstance(&ici, nullptr, &instance_) != VK_SUCCESS) return false;

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance_, &devCount, nullptr);
    if (devCount == 0) return false;
    std::vector<VkPhysicalDevice> devs(devCount);
    vkEnumeratePhysicalDevices(instance_, &devCount, devs.data());
    physical_ = devs[0];
    vkGetPhysicalDeviceMemoryProperties(physical_, &memProps_);
    {
        VkPhysicalDeviceProperties devProps;
        vkGetPhysicalDeviceProperties(physical_, &devProps);
        deviceName_ = devProps.deviceName;
        VK_LOGI("GPU: %s (Vulkan %u.%u.%u)", devProps.deviceName, VK_VERSION_MAJOR(devProps.apiVersion),
                VK_VERSION_MINOR(devProps.apiVersion), VK_VERSION_PATCH(devProps.apiVersion));
    }

    // Prefer a universal (graphics + compute) family: it can also blit and
    // present, which lets the viewfinder go straight to a swapchain.
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> fams(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(physical_, &qn, fams.data());
    int chosen = -1;
    for (uint32_t i = 0; i < qn; ++i) {
        VkQueueFlags f = fams[i].queueFlags;
        if ((f & VK_QUEUE_COMPUTE_BIT) && (f & VK_QUEUE_GRAPHICS_BIT)) { chosen = static_cast<int>(i); break; }
    }
    if (chosen < 0) {
        for (uint32_t i = 0; i < qn; ++i) if (fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { chosen = static_cast<int>(i); break; }
    }
    if (chosen < 0) return false;
    queueFamily_ = static_cast<uint32_t>(chosen);
    queueHasGraphics_ = (fams[queueFamily_].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    if (fams[queueFamily_].timestampValidBits > 0) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(physical_, &props);
        timestampPeriodNs_ = props.limits.timestampPeriod;
    }

    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> devExts(n);
    vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, devExts.data());
    haveSwapchainExt_ = haveSurfaceExt_ && hasExtension(devExts, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#ifdef VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME
    haveAhbExt_ = hasExtension(devExts, VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
#else
    haveAhbExt_ = false;
#endif
    std::vector<const char*> devEnabled;
    if (haveSwapchainExt_) devEnabled.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#ifdef VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME
    if (haveAhbExt_) {
        devEnabled.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
    }
#endif

    // 16-bit shader arithmetic (faster HQ pass) when the GPU supports it.
    VkPhysicalDeviceShaderFloat16Int8FeaturesKHR f16{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR};
    if (hasExtension(devExts, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 feats{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        feats.pNext = &f16;
        vkGetPhysicalDeviceFeatures2(physical_, &feats);
        fp16_ = f16.shaderFloat16 == VK_TRUE;
    }
    if (fp16_) {
        devEnabled.push_back(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
        f16 = VkPhysicalDeviceShaderFloat16Int8FeaturesKHR{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES_KHR};
        f16.shaderFloat16 = VK_TRUE;
    }
    VK_LOGI("16-bit shader arithmetic: %s", fp16_ ? "yes" : "no");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(devEnabled.size());
    dci.ppEnabledExtensionNames = devEnabled.data();
    if (fp16_) dci.pNext = &f16;
    if (vkCreateDevice(physical_, &dci, nullptr, &device_) != VK_SUCCESS) return false;
    vkGetDeviceQueue(device_, queueFamily_, 0, &queue_);

    if (timestampPeriodNs_ > 0) {
        VkQueryPoolCreateInfo qpi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qpi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpi.queryCount = kStamps * kRingSize;
        if (vkCreateQueryPool(device_, &qpi, nullptr, &queryPool_) != VK_SUCCESS) queryPool_ = VK_NULL_HANDLE;
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queueFamily_;
    if (vkCreateCommandPool(device_, &pci, nullptr, &cmdPool_) != VK_SUCCESS) return false;
    if (vkCreateCommandPool(device_, &pci, nullptr, &presentPool_) != VK_SUCCESS) return false;

    for (auto& s : slots_) {
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = cmdPool_;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device_, &cai, &s.cmd) != VK_SUCCESS) return false;
        cai.commandPool = presentPool_;
        if (vkAllocateCommandBuffers(device_, &cai, &s.presentCmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(device_, &fci, nullptr, &s.fence) != VK_SUCCESS) return false;
        if (vkCreateFence(device_, &fci, nullptr, &s.presentFence) != VK_SUCCESS) return false;
        if (vkCreateFence(device_, &fci, nullptr, &s.aiPackFence) != VK_SUCCESS) return false;
        cai.commandPool = cmdPool_;
        if (vkAllocateCommandBuffers(device_, &cai, &s.aiCmd) != VK_SUCCESS) return false;
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(device_, &sci, nullptr, &s.acquireSem) != VK_SUCCESS) return false;
    }
    return true;
}

bool VulkanEngine::createPipelines() {
    auto layoutFor = [&](const std::vector<VkDescriptorType>& types, VkDescriptorSetLayout& out) {
        std::vector<VkDescriptorSetLayoutBinding> b(types.size());
        for (size_t i = 0; i < types.size(); ++i) {
            b[i].binding = static_cast<uint32_t>(i);
            b[i].descriptorType = types[i];
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        ci.bindingCount = static_cast<uint32_t>(b.size());
        ci.pBindings = b.data();
        return vkCreateDescriptorSetLayout(device_, &ci, nullptr, &out) == VK_SUCCESS;
    };
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, unpackLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, cleanLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
                   alignLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER}, renderLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, greenLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, npuPackLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE}, npuUnpackLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, aiApplyLayout_)) return false;
    if (!layoutFor({VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER}, aiFixLayout_)) return false;
    {
        // HQ oversampling needs an R16F image that is both writable and linearly filterable.
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        auto has = [&](VkFormat f) {
            VkFormatProperties fp{};
            vkGetPhysicalDeviceFormatProperties(physical_, f, &fp);
            return (fp.optimalTilingFeatures & need) == need;
        };
        if (has(VK_FORMAT_R16_SFLOAT)) {
            hqFormat_ = VK_FORMAT_R16_SFLOAT;
            hqSupported_ = true;
        } else if (has(VK_FORMAT_R16G16B16A16_SFLOAT)) {
            hqFormat_ = VK_FORMAT_R16G16B16A16_SFLOAT; // 4x memory, but always available
            hqSupported_ = true;
            VK_LOGW("R16F storage unsupported: HQ oversampling uses an RGBA16F image");
        } else {
            hqSupported_ = false;
            VK_LOGW("No usable format: HQ oversampling disabled");
        }
        VK_LOGI("HQ oversampling: %s", hqSupported_ ? (hqFormat_ == VK_FORMAT_R16_SFLOAT ? "R16F" : "RGBA16F") : "unsupported");
    }

    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 24 * kRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16 * kRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 52 * kRingSize},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 14 * kRingSize},
    };
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    // unpack + green, render/clean/align/npuClean per parity, npuPack/npuUnpack per buffer,
    // AI: pack + apply + fix, clean per parity.
    dpi.maxSets = 20 * kRingSize;
    dpi.poolSizeCount = 4;
    dpi.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device_, &dpi, nullptr, &descPool_) != VK_SUCCESS) return false;
    for (auto& s : slots_) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descPool_;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &unpackLayout_;
        if (vkAllocateDescriptorSets(device_, &ai, &s.unpackSet) != VK_SUCCESS) return false;
        for (int par = 0; par < 2; ++par) {
            ai.pSetLayouts = &renderLayout_;
            if (vkAllocateDescriptorSets(device_, &ai, &s.renderSets[par]) != VK_SUCCESS) return false;
            ai.pSetLayouts = &cleanLayout_;
            if (vkAllocateDescriptorSets(device_, &ai, &s.cleanSets[par]) != VK_SUCCESS) return false;
            if (vkAllocateDescriptorSets(device_, &ai, &s.npuCleanSets[par]) != VK_SUCCESS) return false;
            ai.pSetLayouts = &alignLayout_;
            if (vkAllocateDescriptorSets(device_, &ai, &s.alignSets[par]) != VK_SUCCESS) return false;
        }
        for (int b = 0; b < kNpuBufCount; ++b) {
            ai.pSetLayouts = &npuPackLayout_;
            if (vkAllocateDescriptorSets(device_, &ai, &s.npuPackSets[b]) != VK_SUCCESS) return false;
            ai.pSetLayouts = &npuUnpackLayout_;
            if (vkAllocateDescriptorSets(device_, &ai, &s.npuUnpackSets[b]) != VK_SUCCESS) return false;
        }
        ai.pSetLayouts = &greenLayout_;
        if (vkAllocateDescriptorSets(device_, &ai, &s.greenSet) != VK_SUCCESS) return false;
        // AI noise reduction: same binding types as npu pack / unpack.
        ai.pSetLayouts = &npuPackLayout_;
        if (vkAllocateDescriptorSets(device_, &ai, &s.aiPackSet) != VK_SUCCESS) return false;
        ai.pSetLayouts = &aiApplyLayout_;
        if (vkAllocateDescriptorSets(device_, &ai, &s.aiApplySet) != VK_SUCCESS) return false;
        ai.pSetLayouts = &cleanLayout_;
        for (int par = 0; par < 2; ++par)
            if (vkAllocateDescriptorSets(device_, &ai, &s.aiCleanSets[par]) != VK_SUCCESS) return false;
        ai.pSetLayouts = &aiFixLayout_;
        if (vkAllocateDescriptorSets(device_, &ai, &s.aiFixSet) != VK_SUCCESS) return false;
    }

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(device_, &sci, nullptr, &sampler_) != VK_SUCCESS) return false;

    // `layout` is created unless it already exists (A/B variants share their pass's layout).
    auto makePipe = [&](const uint32_t* code, size_t bytes, VkDescriptorSetLayout set,
                        VkPipelineLayout& layout, VkPipeline& pipe, uint32_t pushBytes = 0) {
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &set;
        VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, pushBytes};
        if (pushBytes) {
            pli.pushConstantRangeCount = 1;
            pli.pPushConstantRanges = &push;
        }
        if (!layout && vkCreatePipelineLayout(device_, &pli, nullptr, &layout) != VK_SUCCESS) return false;
        VkShaderModule mod = makeModule(device_, code, bytes);
        if (!mod) return false;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = mod;
        ci.stage.pName = "main";
        ci.layout = layout;
        VkResult r = vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
        vkDestroyShaderModule(device_, mod, nullptr);
        return r == VK_SUCCESS;
    };
    return makePipe(kUnpackSpv, sizeof(kUnpackSpv), unpackLayout_, unpackPipeLayout_, unpackPipe_) &&
           makePipe(kCleanSpv, sizeof(kCleanSpv), cleanLayout_, cleanPipeLayout_, cleanPipe_) &&
           makePipe(kAlignSpv, sizeof(kAlignSpv), alignLayout_, alignPipeLayout_, alignPipe_, sizeof(int32_t)) &&
           makePipe(kRenderSpv, sizeof(kRenderSpv), renderLayout_, renderPipeLayout_, renderPipe_) &&
           (hqFormat_ == VK_FORMAT_R16_SFLOAT
                ? (fp16_ ? makePipe(kGreenFp16Spv, sizeof(kGreenFp16Spv), greenLayout_, greenPipeLayout_, greenPipe_)
                         : makePipe(kGreenSpv, sizeof(kGreenSpv), greenLayout_, greenPipeLayout_, greenPipe_))
                : (fp16_ ? makePipe(kGreenRgbaFp16Spv, sizeof(kGreenRgbaFp16Spv), greenLayout_, greenPipeLayout_, greenPipe_)
                         : makePipe(kGreenRgbaSpv, sizeof(kGreenRgbaSpv), greenLayout_, greenPipeLayout_, greenPipe_))) &&
           // HQ probes / exact-shading reference exist for the phone's path only (16-bit maths, R16F detail image).
           (!fp16_ || hqFormat_ != VK_FORMAT_R16_SFLOAT ||
            (makePipe(kGreenFp16ExactSpv, sizeof(kGreenFp16ExactSpv), greenLayout_, greenPipeLayout_, greenExactPipe_) &&
             makePipe(kGreenFp16Probe1Spv, sizeof(kGreenFp16Probe1Spv), greenLayout_, greenPipeLayout_, greenProbe1Pipe_) &&
             makePipe(kGreenFp16Probe2Spv, sizeof(kGreenFp16Probe2Spv), greenLayout_, greenPipeLayout_, greenProbe2Pipe_))) &&
           makePipe(kNpu_packSpv, sizeof(kNpu_packSpv), npuPackLayout_, npuPackPipeLayout_, npuPackPipe_, sizeof(int32_t)) &&
           makePipe(kNpu_unpackSpv, sizeof(kNpu_unpackSpv), npuUnpackLayout_, npuUnpackPipeLayout_, npuUnpackPipe_, sizeof(int32_t)) &&
           makePipe(kAi_packSpv, sizeof(kAi_packSpv), npuPackLayout_, aiPackPipeLayout_, aiPackPipe_, 12 * sizeof(float)) &&
           makePipe(kAi_applySpv, sizeof(kAi_applySpv), aiApplyLayout_, aiApplyPipeLayout_, aiApplyPipe_, 12 * sizeof(float)) &&
           makePipe(kAi_corrSpv, sizeof(kAi_corrSpv), aiFixLayout_, aiFixPipeLayout_, aiCorrPipe_, 12 * sizeof(float)) &&
           makePipe(kAi_fixSpv, sizeof(kAi_fixSpv), aiFixLayout_, aiFixPipeLayout_, aiFixPipe_, 12 * sizeof(float));
}

void VulkanEngine::release() {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!device_) {
        if (instance_) { vkDestroyInstance(instance_, nullptr); instance_ = VK_NULL_HANDLE; }
        return;
    }
    aiStopWorker();
    drainAll();
    stopSubmitThread();
    if (npuAllocThread_.joinable()) npuAllocThread_.join();
    destroySwapchain();
    {
        std::lock_guard<std::mutex> wl(windowMutex_);
        if (pendingWindow_) { ANativeWindow_release(pendingWindow_); pendingWindow_ = nullptr; }
        windowChanged_ = false;
    }
    if (window_) { ANativeWindow_release(window_); window_ = nullptr; }
    destroyResources();
    for (auto& s : slots_) {
        if (s.fence) vkDestroyFence(device_, s.fence, nullptr);
        if (s.presentFence) vkDestroyFence(device_, s.presentFence, nullptr);
        if (s.aiPackFence) vkDestroyFence(device_, s.aiPackFence, nullptr);
        if (s.acquireSem) vkDestroySemaphore(device_, s.acquireSem, nullptr);
        s = Slot{};
    }
    if (sampler_) vkDestroySampler(device_, sampler_, nullptr);
    if (unpackPipe_) vkDestroyPipeline(device_, unpackPipe_, nullptr);
    if (renderPipe_) vkDestroyPipeline(device_, renderPipe_, nullptr);
    if (cleanPipe_) vkDestroyPipeline(device_, cleanPipe_, nullptr);
    if (alignPipe_) vkDestroyPipeline(device_, alignPipe_, nullptr);
    if (greenPipe_) vkDestroyPipeline(device_, greenPipe_, nullptr);
    for (VkPipeline* p : {&aiPackPipe_, &aiApplyPipe_, &aiCorrPipe_, &aiFixPipe_}) {
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
        *p = VK_NULL_HANDLE;
    }
    for (VkPipelineLayout* l : {&aiPackPipeLayout_, &aiApplyPipeLayout_, &aiFixPipeLayout_}) {
        if (*l) vkDestroyPipelineLayout(device_, *l, nullptr);
        *l = VK_NULL_HANDLE;
    }
    if (aiApplyLayout_) vkDestroyDescriptorSetLayout(device_, aiApplyLayout_, nullptr);
    if (aiFixLayout_) vkDestroyDescriptorSetLayout(device_, aiFixLayout_, nullptr);
    aiApplyLayout_ = aiFixLayout_ = VK_NULL_HANDLE;
    if (npuPackPipe_) vkDestroyPipeline(device_, npuPackPipe_, nullptr);
    if (npuUnpackPipe_) vkDestroyPipeline(device_, npuUnpackPipe_, nullptr);
    if (npuPackPipeLayout_) vkDestroyPipelineLayout(device_, npuPackPipeLayout_, nullptr);
    if (npuUnpackPipeLayout_) vkDestroyPipelineLayout(device_, npuUnpackPipeLayout_, nullptr);
    if (npuPackLayout_) vkDestroyDescriptorSetLayout(device_, npuPackLayout_, nullptr);
    if (npuUnpackLayout_) vkDestroyDescriptorSetLayout(device_, npuUnpackLayout_, nullptr);
    npuPackPipe_ = npuUnpackPipe_ = VK_NULL_HANDLE;
    npuPackPipeLayout_ = npuUnpackPipeLayout_ = VK_NULL_HANDLE;
    npuPackLayout_ = npuUnpackLayout_ = VK_NULL_HANDLE;
    npuRunner_.shutdown();
    for (VkPipeline* p : {&greenProbe1Pipe_, &greenProbe2Pipe_, &greenExactPipe_}) {
        if (*p) vkDestroyPipeline(device_, *p, nullptr);
        *p = VK_NULL_HANDLE;
    }
    if (greenPipeLayout_) vkDestroyPipelineLayout(device_, greenPipeLayout_, nullptr);
    if (greenLayout_) vkDestroyDescriptorSetLayout(device_, greenLayout_, nullptr);
    greenPipe_ = VK_NULL_HANDLE;
    greenPipeLayout_ = VK_NULL_HANDLE;
    greenLayout_ = VK_NULL_HANDLE;
    if (alignPipeLayout_) vkDestroyPipelineLayout(device_, alignPipeLayout_, nullptr);
    if (alignLayout_) vkDestroyDescriptorSetLayout(device_, alignLayout_, nullptr);
    alignPipe_ = VK_NULL_HANDLE;
    alignPipeLayout_ = VK_NULL_HANDLE;
    alignLayout_ = VK_NULL_HANDLE;
    if (cleanPipeLayout_) vkDestroyPipelineLayout(device_, cleanPipeLayout_, nullptr);
    if (cleanLayout_) vkDestroyDescriptorSetLayout(device_, cleanLayout_, nullptr);
    cleanPipe_ = VK_NULL_HANDLE;
    cleanPipeLayout_ = VK_NULL_HANDLE;
    cleanLayout_ = VK_NULL_HANDLE;
    if (unpackPipeLayout_) vkDestroyPipelineLayout(device_, unpackPipeLayout_, nullptr);
    if (renderPipeLayout_) vkDestroyPipelineLayout(device_, renderPipeLayout_, nullptr);
    if (unpackLayout_) vkDestroyDescriptorSetLayout(device_, unpackLayout_, nullptr);
    if (renderLayout_) vkDestroyDescriptorSetLayout(device_, renderLayout_, nullptr);
    if (descPool_) vkDestroyDescriptorPool(device_, descPool_, nullptr);
    if (cmdPool_) vkDestroyCommandPool(device_, cmdPool_, nullptr);
    if (presentPool_) vkDestroyCommandPool(device_, presentPool_, nullptr);
    presentPool_ = VK_NULL_HANDLE;
    if (queryPool_) vkDestroyQueryPool(device_, queryPool_, nullptr);
    queryPool_ = VK_NULL_HANDLE;
    vkDestroyDevice(device_, nullptr);
    vkDestroyInstance(instance_, nullptr);
    sampler_ = VK_NULL_HANDLE;
    unpackPipe_ = renderPipe_ = VK_NULL_HANDLE;
    unpackPipeLayout_ = renderPipeLayout_ = VK_NULL_HANDLE;
    unpackLayout_ = renderLayout_ = VK_NULL_HANDLE;
    descPool_ = VK_NULL_HANDLE;
    cmdPool_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    instance_ = VK_NULL_HANDLE;
    geom_ = {};
    initialized_ = false;
}

// Waits for every in-flight frame and every encoder hold.
void VulkanEngine::drainAll() {
    if (!device_) return;
    {
        std::unique_lock<std::mutex> lk(encoderMutex_);
        encoderCv_.wait_for(lk, std::chrono::seconds(2), [&] {
            for (auto& s : slots_) if (s.encoderHold) return false;
            return true;
        });
    }
    flushSubmits();
    std::lock_guard<std::mutex> q(queueMutex_);
    vkQueueWaitIdle(queue_);
}

void VulkanEngine::startSubmitThread() {
    if (submitThread_.joinable()) return;
    submitStop_ = false;
    submitThread_ = std::thread([this] { submitLoop(); });
}

void VulkanEngine::stopSubmitThread() {
    if (!submitThread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lk(submitMutex_);
        submitStop_ = true;
    }
    submitCv_.notify_all();
    submitThread_.join();
}

void VulkanEngine::flushSubmits() {
    std::unique_lock<std::mutex> lk(submitMutex_);
    submitCv_.wait(lk, [&] { return (submitJobs_.empty() && !submitBusy_) || !submitThread_.joinable(); });
}

// Submit thread: acquire a swapchain image (may wait for the display), copy
// the frame's viewfinder image into it and present. Runs after the frame's
// compute submit, so queue order makes the viewfinder image ready.
void VulkanEngine::presentViewfinder(Slot& s) {
    if (!swapchain_ || swapchainStale_) { ++vfSkipped_; return; }
    // The slot's previous copy must be done before its command buffer / semaphore are reused.
    if (vkWaitForFences(device_, 1, &s.presentFence, VK_TRUE, kFenceTimeoutNs) != VK_SUCCESS) { ++vfSkipped_; return; }
    uint32_t imageIndex = 0;
    VkResult ar = vkAcquireNextImageKHR(device_, swapchain_, 100000000ull, s.acquireSem, VK_NULL_HANDLE, &imageIndex);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR || ar == VK_ERROR_SURFACE_LOST_KHR) { swapchainStale_ = true; ++vfSkipped_; return; }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) { ++vfSkipped_; return; }

    VkCommandBuffer cb = s.presentCmd;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    VkImage dst = swapImages_[imageIndex];
    VkImageMemoryBarrier toDst = imageBarrier(dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &toDst);
    const int outW = geom_.outW, outH = geom_.outH;
    const float zs = zoomScale_;
    const bool zoom = zs > 1.001f && queueHasGraphics_;
    if (!zoom && swapExtent_.width == static_cast<uint32_t>(outW) && swapExtent_.height == static_cast<uint32_t>(outH)) {
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = region.srcSubresource;
        region.extent = {swapExtent_.width, swapExtent_.height, 1};
        vkCmdCopyImage(cb, vfImage_.image, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstSubresource = blit.srcSubresource;
        blit.srcOffsets[1] = {outW, outH, 1};
        if (zoom) {
            // Same mapping as the UI's tap maths: screen p -> frame c + (p - c) / scale.
            const float cx = zoomCx_, cy = zoomCy_;
            blit.srcOffsets[0] = {static_cast<int32_t>(cx * (1.0f - 1.0f / zs) * outW), static_cast<int32_t>(cy * (1.0f - 1.0f / zs) * outH), 0};
            blit.srcOffsets[1] = {static_cast<int32_t>((cx + (1.0f - cx) / zs) * outW), static_cast<int32_t>((cy + (1.0f - cy) / zs) * outH), 1};
        }
        blit.dstOffsets[1] = {static_cast<int32_t>(swapExtent_.width), static_cast<int32_t>(swapExtent_.height), 1};
        vkCmdBlitImage(cb, vfImage_.image, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_LINEAR);
    }
    VkImageMemoryBarrier toPresent = imageBarrier(dst, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &toPresent);
    vkEndCommandBuffer(cb);

    vkResetFences(device_, 1, &s.presentFence);
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &s.acquireSem;
    si.pWaitDstStageMask = &waitStage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &swapRenderDone_[imageIndex];
    std::lock_guard<std::mutex> q(queueMutex_);
    if (vkQueueSubmit(queue_, 1, &si, s.presentFence) != VK_SUCCESS) {
        VkSubmitInfo empty{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        vkQueueSubmit(queue_, 0, &empty, s.presentFence);
        ++vfSkipped_;
        return;
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &swapRenderDone_[imageIndex];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &imageIndex;
    VkResult pr = vkQueuePresentKHR(queue_, &pi);
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_ERROR_SURFACE_LOST_KHR) swapchainStale_ = true;
    // Present pacing: a gap well over one camera frame is a visible hitch.
    auto now = Clock::now();
    if (pacingReset_.exchange(false)) lastPresent_ = {};
    if (lastPresent_.time_since_epoch().count() != 0) {
        double gap = std::chrono::duration<double, std::milli>(now - lastPresent_).count();
        if (gap > 1.5 * frameBudgetMs_.load()) ++vfHitches_;
        double prev = vfMaxGapMs_.load();
        if (gap > prev) vfMaxGapMs_ = gap;
    }
    lastPresent_ = now;
}

void VulkanEngine::submitLoop() {
    for (;;) {
        SubmitJob job;
        {
            std::unique_lock<std::mutex> lk(submitMutex_);
            submitCv_.wait(lk, [&] { return submitStop_ || !submitJobs_.empty(); });
            if (submitJobs_.empty()) return; // stop requested and nothing left
            job = submitJobs_.front();
            submitJobs_.pop_front();
            submitBusy_ = true;
        }
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &job.cb;
        bool ok;
        {
            std::lock_guard<std::mutex> q(queueMutex_);
            ok = vkQueueSubmit(queue_, 1, &si, job.fence) == VK_SUCCESS;
            if (!ok) {
                VK_LOGE("vkQueueSubmit failed");
                VkSubmitInfo empty{VK_STRUCTURE_TYPE_SUBMIT_INFO}; // still signal the fence so the slot isn't wedged
                vkQueueSubmit(queue_, 0, &empty, job.fence);
            }
        }
        if (ok && job.present) presentViewfinder(slots_[job.slot]);
        // Non-blocking reap of any GPU slot whose fence has signalled: hands
        // completed npu_pack buffers to the NPU worker and frees unpacked outputs.
        reapCompletedNpuSlots();
        {
            std::lock_guard<std::mutex> lk(submitMutex_);
            submitBusy_ = false;
        }
        submitCv_.notify_all();
    }
}

void VulkanEngine::reapCompletedNpuSlots() {
    for (int i = 0; i < kRingSize; ++i) {
        Slot& s = slots_[i];
        if (!s.npuPendingFence) continue;
        if (vkGetFenceStatus(device_, s.fence) != VK_SUCCESS) continue;
        s.npuPendingFence = false;

        int unpackOut = s.npuUnpackOutIdx;
        s.npuUnpackOutIdx = -1;
        int packIn = s.npuPackInIdx;
        int packOut = s.npuPackOutIdx;
        uint64_t packFrameId = s.npuPackFrameId;
        int pw = s.npuPackW, ph = s.npuPackH, pch = s.npuPackCh;
        s.npuPackInIdx = -1;
        s.npuPackOutIdx = -1;

        NpuBufferView inV{}, outV{};
        bool doSubmit = false;
        {
            std::lock_guard<std::mutex> lk(npuMutex_);
            if (unpackOut >= 0 && unpackOut < kNpuBufCount &&
                npuOutBufs_[unpackOut].state == NpuOutState::GpuUnpacking) {
                npuOutBufs_[unpackOut].state = NpuOutState::Free;
                npuOutBufs_[unpackOut].frameId = 0;
            }
            if (packIn >= 0 && packIn < kNpuBufCount && packOut >= 0 && packOut < kNpuBufCount &&
                npuInBufs_[packIn].state == NpuInState::GpuPacking &&
                npuOutBufs_[packOut].state == NpuOutState::Free) {
                npuInBufs_[packIn].state = NpuInState::NpuOwned;
                npuOutBufs_[packOut].state = NpuOutState::NpuOwned;
                npuOutBufs_[packOut].frameId = packFrameId;
                inV = {npuInBufs_[packIn].ahb, npuInBufs_[packIn].vk.mapped, static_cast<size_t>(npuInBufs_[packIn].vk.size)};
                outV = {npuOutBufs_[packOut].ahb, npuOutBufs_[packOut].vk.mapped, static_cast<size_t>(npuOutBufs_[packOut].vk.size)};
                doSubmit = true;
            } else if (packIn >= 0 && packIn < kNpuBufCount &&
                       npuInBufs_[packIn].state == NpuInState::GpuPacking) {
                // No free output buffer: return input buffer cleanly without stalling.
                npuInBufs_[packIn].state = NpuInState::Free;
                npuInBufs_[packIn].frameId = 0;
            }
        }
        if (doSubmit) {
            if (!npuRunner_.submit(packFrameId, packIn, packOut, inV, outV, pw, ph, pch)) {
                std::lock_guard<std::mutex> lk(npuMutex_);
                npuInBufs_[packIn].state = NpuInState::Free;
                npuOutBufs_[packOut].state = NpuOutState::Free;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Resources
// ---------------------------------------------------------------------------

int32_t VulkanEngine::findMemoryType(uint32_t bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) {
    for (int pass = 0; pass < 2; ++pass) {
        VkMemoryPropertyFlags want = pass == 0 ? (required | preferred) : required;
        for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (memProps_.memoryTypes[i].propertyFlags & want) == want) return static_cast<int32_t>(i);
        }
    }
    return -1;
}

bool VulkanEngine::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostCached, Buffer& out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bi, nullptr, &out.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device_, out.buffer, &req);
    // Uploads: plain HOST_VISIBLE|COHERENT (write-combined, ideal for memcpy).
    // Read-backs: HOST_CACHED, otherwise CPU reads crawl through uncached memory.
    VkMemoryPropertyFlags required = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    VkMemoryPropertyFlags preferred = hostCached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int32_t type = findMemoryType(req.memoryTypeBits, required, preferred);
    if (type < 0) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(type);
    if (vkAllocateMemory(device_, &ai, nullptr, &out.memory) != VK_SUCCESS) return false;
    vkBindBufferMemory(device_, out.buffer, out.memory, 0);
    if (vkMapMemory(device_, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS) return false;
    out.size = size;
    out.coherent = (memProps_.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    out.memType = static_cast<uint32_t>(type);
    return true;
}

void VulkanEngine::destroyBuffer(Buffer& b) {
    if (b.mapped) vkUnmapMemory(device_, b.memory);
    if (b.buffer) vkDestroyBuffer(device_, b.buffer, nullptr);
    if (b.memory) vkFreeMemory(device_, b.memory, nullptr);
    b = Buffer{};
}

bool VulkanEngine::createImage(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, Image& out) {
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device_, &ii, nullptr, &out.image) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device_, out.image, &req);
    int32_t type = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (type < 0) return false;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(type);
    if (vkAllocateMemory(device_, &ai, nullptr, &out.memory) != VK_SUCCESS) return false;
    vkBindImageMemory(device_, out.image, out.memory, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return vkCreateImageView(device_, &vi, nullptr, &out.view) == VK_SUCCESS;
}

void VulkanEngine::destroyImage(Image& img) {
    if (img.view) vkDestroyImageView(device_, img.view, nullptr);
    if (img.image) vkDestroyImage(device_, img.image, nullptr);
    if (img.memory) vkFreeMemory(device_, img.memory, nullptr);
    img = Image{};
}

bool VulkanEngine::npuShadersAvailable() const {
    return npuPackPipe_ != VK_NULL_HANDLE && npuUnpackPipe_ != VK_NULL_HANDLE;
}

bool VulkanEngine::createNpuSharedBuffer(VkDeviceSize bytes, NpuSharedBuffer& out) {
    out = NpuSharedBuffer{};
#ifdef VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME
    if (haveAhbExt_) {
        AHardwareBuffer_Desc desc{};
        desc.width = static_cast<uint32_t>(bytes);
        desc.height = 1;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                     AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                     AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
        AHardwareBuffer* ahb = nullptr;
        if (AHardwareBuffer_allocate(&desc, &ahb) == 0 && ahb) {
            auto getProps = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
                vkGetDeviceProcAddr(device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
            VkAndroidHardwareBufferPropertiesANDROID props{
                VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
            if (getProps && getProps(device_, ahb, &props) == VK_SUCCESS) {
                VkExternalMemoryBufferCreateInfo extBuf{
                    VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
                extBuf.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
                VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bi.pNext = &extBuf;
                bi.size = bytes;
                bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                if (vkCreateBuffer(device_, &bi, nullptr, &out.vk.buffer) == VK_SUCCESS) {
                    int32_t type = findMemoryType(props.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    if (type < 0) type = findMemoryType(props.memoryTypeBits, 0, 0);
                    if (type >= 0) {
                        VkImportAndroidHardwareBufferInfoANDROID importInfo{
                            VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID};
                        importInfo.buffer = ahb;
                        VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
                        ded.pNext = &importInfo;
                        ded.buffer = out.vk.buffer;
                        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                        ai.pNext = &ded;
                        ai.allocationSize = props.allocationSize;
                        ai.memoryTypeIndex = static_cast<uint32_t>(type);
                        if (vkAllocateMemory(device_, &ai, nullptr, &out.vk.memory) == VK_SUCCESS) {
                            vkBindBufferMemory(device_, out.vk.buffer, out.vk.memory, 0);
                            void* ptr = nullptr;
                            if (AHardwareBuffer_lock(ahb,
                                                     AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                                                         AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                                     -1, nullptr, &ptr) == 0) {
                                out.vk.mapped = ptr;
                            }
                            out.vk.size = bytes;
                            out.vk.coherent = true;
                            out.vk.memType = static_cast<uint32_t>(type);
                            out.ahb = ahb;
                            out.zeroCopy = true;
                            return true;
                        }
                    }
                    vkDestroyBuffer(device_, out.vk.buffer, nullptr);
                    out.vk.buffer = VK_NULL_HANDLE;
                }
            }
            AHardwareBuffer_release(ahb);
        }
        VK_LOGW("NPU shared buffer: AHardwareBuffer import failed, falling back to host-visible staging");
    }
#endif
    if (!createBuffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, out.vk)) return false;
    out.ahb = nullptr;
    out.zeroCopy = false;
    return true;
}

void VulkanEngine::destroyNpuSharedBuffer(NpuSharedBuffer& b) {
    if (b.ahb) {
        if (b.vk.mapped) AHardwareBuffer_unlock(b.ahb, nullptr);
        if (b.vk.buffer) vkDestroyBuffer(device_, b.vk.buffer, nullptr);
        if (b.vk.memory) vkFreeMemory(device_, b.vk.memory, nullptr);
        AHardwareBuffer_release(b.ahb);
        b = NpuSharedBuffer{};
        return;
    }
    destroyBuffer(b.vk);
    b = NpuSharedBuffer{};
}

void VulkanEngine::requestNpuBuffersAsync(uint32_t quadW, uint32_t quadH, int channels) {
    if (npuBuffersReady_.load() || npuAllocInProgress_.exchange(true)) return;
    if (npuAllocThread_.joinable()) npuAllocThread_.join();
    npuAllocThread_ = std::thread([this, quadW, quadH, channels] {
        const auto t0 = Clock::now();
        const size_t pixels = static_cast<size_t>(quadW) * quadH;
        const VkDeviceSize needBytes = ((pixels + 1) / 2) * 2 * static_cast<size_t>(channels) * sizeof(uint16_t);
        bool ok = true;
        NpuInSlot newIn[kNpuBufCount];
        NpuOutSlot newOut[kNpuBufCount];
        Image newClean{};
        for (int i = 0; i < kNpuBufCount && ok; ++i) {
            ok = createNpuSharedBuffer(needBytes, newIn[i]) && createNpuSharedBuffer(needBytes, newOut[i]);
        }
        if (ok) {
            ok = createImage(quadW, quadH, VK_FORMAT_R16G16B16A16_SFLOAT,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, newClean);
        }
        if (!ok) {
            VK_LOGE("Failed to allocate async NPU shared buffers / image");
            for (int i = 0; i < kNpuBufCount; ++i) {
                destroyNpuSharedBuffer(newIn[i]);
                destroyNpuSharedBuffer(newOut[i]);
            }
            destroyImage(newClean);
            npuAllocInProgress_ = false;
            return;
        }
        bool zc = true;
        {
            std::lock_guard<std::mutex> lk(npuMutex_);
            for (int i = 0; i < kNpuBufCount; ++i) {
                npuInBufs_[i] = newIn[i];
                npuInBufs_[i].state = NpuInState::Free;
                npuOutBufs_[i] = newOut[i];
                npuOutBufs_[i].state = NpuOutState::Free;
                zc = zc && npuInBufs_[i].zeroCopy && npuOutBufs_[i].zeroCopy;
            }
            npuCleanImage_ = newClean;
            npuZeroCopy_ = zc;
        }
        // Write per-slot descriptor sets once (no slot is using them yet).
        writeAllNpuDescriptors();
        npuCleanNeedLayoutInit_ = true;
        npuBuffersReady_ = true;
        npuAllocInProgress_ = false;
        VK_LOGI("NPU shared buffers ready (%dx in/out, %ux%ux%d, %zu bytes each) in %.2f ms (off camera thread), path=%s",
                kNpuBufCount, quadW, quadH, channels, static_cast<size_t>(needBytes), msSince(t0),
                zc ? "zero-copy AHardwareBuffer" : "host-visible staging fallback");
    });
}

void VulkanEngine::destroyNpuBuffers() {
    if (npuAllocThread_.joinable()) npuAllocThread_.join();
    npuBuffersReady_ = false;
    npuCleanNeedLayoutInit_ = false;
    npuZeroCopy_ = false;
    std::lock_guard<std::mutex> lk(npuMutex_);
    for (int i = 0; i < kNpuBufCount; ++i) {
        destroyNpuSharedBuffer(npuInBufs_[i]);
        npuInBufs_[i].state = NpuInState::Free;
        npuInBufs_[i].frameId = 0;
        destroyNpuSharedBuffer(npuOutBufs_[i]);
        npuOutBufs_[i].state = NpuOutState::Free;
        npuOutBufs_[i].frameId = 0;
    }
    destroyImage(npuCleanImage_);
    for (auto& s : slots_) {
        s.npuPackInIdx = -1;
        s.npuPackOutIdx = -1;
        s.npuUnpackOutIdx = -1;
        s.npuPendingFence = false;
    }
}

void VulkanEngine::drainNpuResultsLocked() {
    NpuResult r;
    while (npuRunner_.pollResult(&r)) {
        if (r.inIdx >= 0 && r.inIdx < kNpuBufCount &&
            npuInBufs_[r.inIdx].state == NpuInState::NpuOwned) {
            npuInBufs_[r.inIdx].state = NpuInState::Free;
            npuInBufs_[r.inIdx].frameId = 0;
        }
        if (r.outIdx >= 0 && r.outIdx < kNpuBufCount &&
            npuOutBufs_[r.outIdx].state == NpuOutState::NpuOwned) {
            npuOutBufs_[r.outIdx].state = NpuOutState::Ready;
            npuOutBufs_[r.outIdx].frameId = r.frameId;
        }
    }
}

void VulkanEngine::writeAllNpuDescriptors() {
    auto w = [](VkDescriptorSet set, uint32_t binding, VkDescriptorType type) {
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstSet = set;
        x.dstBinding = binding;
        x.descriptorCount = 1;
        x.descriptorType = type;
        return x;
    };
    VkDescriptorImageInfo quadStorage{VK_NULL_HANDLE, quadImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo npuCleanStorage{VK_NULL_HANDLE, npuCleanImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo motion{VK_NULL_HANDLE, motionImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    for (auto& s : slots_) {
        VkDescriptorBufferInfo params{s.params.buffer, 0, VK_WHOLE_SIZE};
        for (int b = 0; b < kNpuBufCount; ++b) {
            VkDescriptorBufferInfo npuIn{npuInBufs_[b].vk.buffer, 0, VK_WHOLE_SIZE};
            VkDescriptorBufferInfo npuOut{npuOutBufs_[b].vk.buffer, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet packW[3] = {
                w(s.npuPackSets[b], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                w(s.npuPackSets[b], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                w(s.npuPackSets[b], 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
            };
            packW[0].pBufferInfo = &params;
            packW[1].pImageInfo = &quadStorage;
            packW[2].pBufferInfo = &npuIn;
            vkUpdateDescriptorSets(device_, 3, packW, 0, nullptr);

            VkWriteDescriptorSet unpackW[4] = {
                w(s.npuUnpackSets[b], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                w(s.npuUnpackSets[b], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                w(s.npuUnpackSets[b], 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
                w(s.npuUnpackSets[b], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            };
            unpackW[0].pBufferInfo = &params;
            unpackW[1].pImageInfo = &quadStorage;
            unpackW[2].pBufferInfo = &npuOut;
            unpackW[3].pImageInfo = &npuCleanStorage;
            vkUpdateDescriptorSets(device_, 4, unpackW, 0, nullptr);
        }
        for (int par = 0; par < 2; ++par) {
            VkDescriptorImageInfo target{VK_NULL_HANDLE, pingPong(par).view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo prev{VK_NULL_HANDLE, pingPong(par ^ 1).view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet cw[5] = {
                w(s.npuCleanSets[par], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                w(s.npuCleanSets[par], 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                w(s.npuCleanSets[par], 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                w(s.npuCleanSets[par], 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
                w(s.npuCleanSets[par], 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
            };
            cw[0].pBufferInfo = &params;
            cw[1].pImageInfo = &npuCleanStorage;
            cw[2].pImageInfo = &prev;
            cw[3].pImageInfo = &target;
            cw[4].pImageInfo = &motion;
            vkUpdateDescriptorSets(device_, 5, cw, 0, nullptr);
        }
    }
}

void VulkanEngine::destroyResources() {
    for (auto& s : slots_) {
        destroyBuffer(s.raw);
        destroyBuffer(s.shading);
        destroyBuffer(s.params);
        destroyBuffer(s.p010);
        destroyBuffer(s.vfReadback);
        s.vfReadbackPending = false;
    }
    destroyImage(quadImage_);
    destroyImage(cleanImage_);
    destroyImage(historyImage_);
    destroyImage(curLowImage_);
    destroyImage(histLowImage_);
    destroyImage(motionImage_);
    destroyImage(vfImage_);
    destroyImage(greenImage_);
    destroyNpuBuffers();
    destroyAiResources();
    historyValid_ = false;
    alignThrottled_ = false;
    nrThrottled_ = false;
    hqThrottled_ = false;
    overBudgetFrames_ = 0;
    geom_ = {};
}

bool VulkanEngine::ensureResources(const Geometry& g) {
    if (g == geom_ && quadImage_.image) return true;
    drainAll();
    destroyResources();

    const uint32_t quadW = static_cast<uint32_t>(g.rawW / 2), quadH = static_cast<uint32_t>(g.rawH / 2);
    const VkDeviceSize rawBytes = static_cast<VkDeviceSize>(g.stride) * g.rawH + 8; // +8: shader reads whole words
    const VkDeviceSize shadingBytes = sizeof(float) * std::max(g.shadingFloats, 4);
    const VkDeviceSize p010Bytes = static_cast<VkDeviceSize>(g.outW) * g.outH * 3;
    const VkDeviceSize vfBytes = static_cast<VkDeviceSize>(g.outW) * g.outH * 4;

    for (auto& s : slots_) {
        if (!createBuffer(rawBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, s.raw) ||
            !createBuffer(shadingBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, s.shading) ||
            !createBuffer(sizeof(FrameParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false, s.params) ||
            !createBuffer(p010Bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, s.p010) ||
            !createBuffer(vfBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, s.vfReadback)) {
            VK_LOGE("Failed to allocate per-slot buffers");
            destroyResources();
            return false;
        }
    }
    if (!createImage(quadW, quadH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, quadImage_) ||
        // Full-res green for HQ oversampling (1x1 placeholder when unsupported, so descriptors stay valid).
        // HQ luma detail at quad resolution (1x1 placeholder when unsupported, so descriptors stay valid).
        !createImage(hqSupported_ ? quadW : 1u, hqSupported_ ? quadH : 1u,
                     hqSupported_ ? hqFormat_ : VK_FORMAT_R16G16B16A16_SFLOAT,
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, greenImage_) ||
        !createImage(quadW, quadH, VK_FORMAT_R16G16B16A16_SFLOAT,
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, cleanImage_) ||
        !createImage(quadW, quadH, VK_FORMAT_R16G16B16A16_SFLOAT,
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, historyImage_) ||
        !createImage((quadW + 3) / 4, (quadH + 3) / 4, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, curLowImage_) ||
        !createImage((quadW + 3) / 4, (quadH + 3) / 4, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, histLowImage_) ||
        !createImage((quadW + 31) / 32, (quadH + 31) / 32, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, motionImage_) ||
        !createImage(static_cast<uint32_t>(g.outW), static_cast<uint32_t>(g.outH), VK_FORMAT_R8G8B8A8_UNORM,
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, vfImage_)) {
        VK_LOGE("Failed to allocate intermediate images");
        destroyResources();
        return false;
    }

    // Both images live in GENERAL for their whole lifetime.
    VkCommandBuffer cb = slots_[0].cmd;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier bars[8] = {
        imageBarrier(greenImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(curLowImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(histLowImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(motionImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(quadImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(cleanImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(historyImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
        imageBarrier(vfImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL),
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 8, bars);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    flushSubmits();
    {
        std::lock_guard<std::mutex> q(queueMutex_);
        vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue_);
    }

    geom_ = g;
    graceFrames_ = 48; // first ~2 s after (re)allocation don't count towards the budget guard
    for (auto& s : slots_) writeDescriptors(s);
    swapchainStale_ = true; // viewfinder extent may need to follow the new output size
    VK_LOGI("GPU resources: raw %dx%d (stride %d) -> quad %ux%u -> out %dx%d",
            g.rawW, g.rawH, g.stride, quadW, quadH, g.outW, g.outH);
    {
        auto flags = [&](uint32_t t) {
            VkMemoryPropertyFlags f = memProps_.memoryTypes[t].propertyFlags;
            std::string s;
            if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) s += " device-local";
            if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) s += " host-visible";
            if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) s += " coherent";
            if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) s += " cached";
            return s;
        };
        VK_LOGI("Memory: raw upload type %u (%s), P010 type %u (%s)", slots_[0].raw.memType,
                flags(slots_[0].raw.memType).c_str(), slots_[0].p010.memType, flags(slots_[0].p010.memType).c_str());
    }
    return true;
}

// Temporal NR ping-pongs between two quad-size images (no per-frame history
// copy): on parity p, clean writes pingPong(p) and reads pingPong(1 - p) as
// history; render samples pingPong(p). Each slot has a set pair per parity.
void VulkanEngine::writeDescriptors(Slot& s) {
    for (int par = 0; par < 2; ++par) writeDescriptors(s, par);
}

void VulkanEngine::writeDescriptors(Slot& s, int par) {
    const Image& target = pingPong(par);
    const Image& prev = pingPong(par ^ 1);
    const VkDescriptorSet renderSet = s.renderSets[par], cleanSet = s.cleanSets[par], alignSet = s.alignSets[par];
    VkDescriptorBufferInfo params{s.params.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo raw{s.raw.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo shading{s.shading.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo p010{s.p010.buffer, 0, VK_WHOLE_SIZE};
    // With AI noise reduction each slot keeps its own quad / HQ detail until its delayed render.
    const Image& quad = aiActive_ ? s.aiQuad : quadImage_;
    const Image& green = aiActive_ ? s.aiGreen : greenImage_;
    VkDescriptorImageInfo quadStorage{VK_NULL_HANDLE, quad.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo cleanStorage{VK_NULL_HANDLE, target.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo historyStorage{VK_NULL_HANDLE, prev.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo quadSampled{sampler_, target.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo curLow{VK_NULL_HANDLE, curLowImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo histLow{VK_NULL_HANDLE, histLowImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo motion{VK_NULL_HANDLE, motionImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo vf{VK_NULL_HANDLE, vfImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo greenStorage{VK_NULL_HANDLE, green.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo greenSampled{sampler_, green.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo quadRawSampled{sampler_, quad.view, VK_IMAGE_LAYOUT_GENERAL};

    auto w = [](VkDescriptorSet set, uint32_t binding, VkDescriptorType type) {
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstSet = set;
        x.dstBinding = binding;
        x.descriptorCount = 1;
        x.descriptorType = type;
        return x;
    };
    VkDescriptorImageInfo historySampled{sampler_, prev.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[28] = {
        w(s.greenSet, 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.greenSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(s.greenSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.greenSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.greenSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(renderSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        w(renderSet, 5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        w(s.unpackSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(s.unpackSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.unpackSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.unpackSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(renderSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(renderSet, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        w(renderSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(renderSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(cleanSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(cleanSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(cleanSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(cleanSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(cleanSet, 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(alignSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(alignSet, 6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
        w(alignSet, 7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
    };
    writes[0].pImageInfo = &quadStorage;
    writes[1].pBufferInfo = &params;
    writes[2].pBufferInfo = &raw;
    writes[3].pBufferInfo = &shading;
    writes[4].pImageInfo = &greenStorage;
    writes[5].pImageInfo = &greenSampled;
    writes[6].pImageInfo = &quadRawSampled;
    writes[7].pBufferInfo = &params;
    writes[8].pBufferInfo = &raw;
    writes[9].pBufferInfo = &shading;
    writes[10].pImageInfo = &quadStorage;
    writes[11].pBufferInfo = &params;
    writes[12].pImageInfo = &quadSampled;
    writes[13].pImageInfo = &vf;
    writes[14].pBufferInfo = &p010;
    writes[15].pBufferInfo = &params;
    writes[16].pImageInfo = &quadStorage;
    writes[17].pImageInfo = &historyStorage;
    writes[18].pImageInfo = &cleanStorage;
    writes[19].pImageInfo = &motion;
    writes[20].pBufferInfo = &params;
    writes[21].pImageInfo = &quadStorage;
    writes[22].pImageInfo = &historyStorage;
    writes[23].pImageInfo = &curLow;
    writes[24].pImageInfo = &histLow;
    writes[25].pImageInfo = &motion;
    writes[26].pImageInfo = &quadRawSampled;
    writes[27].pImageInfo = &historySampled;
    vkUpdateDescriptorSets(device_, 28, writes, 0, nullptr);
    if (!aiActive_) return;
    // AI: clean reads the denoised quad; pack reads the quad, writes the model input;
    // apply reads the quad + model output, writes the denoised quad.
    VkDescriptorImageInfo aiDen{VK_NULL_HANDLE, aiDenImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo aiIn{s.aiIn.buffer, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo aiOut{s.aiOut.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorSet aiClean = s.aiCleanSets[par];
    VkWriteDescriptorSet aw[13] = {
        w(aiClean, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(aiClean, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(aiClean, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(aiClean, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(aiClean, 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiPackSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(s.aiPackSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiPackSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.aiApplySet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(s.aiApplySet, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiApplySet, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
        w(s.aiApplySet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiApplySet, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
    };
    aw[0].pBufferInfo = &params;
    aw[1].pImageInfo = &aiDen;
    aw[2].pImageInfo = &historyStorage;
    aw[3].pImageInfo = &cleanStorage;
    aw[4].pImageInfo = &motion;
    aw[5].pBufferInfo = &params;
    aw[6].pImageInfo = &quadStorage;
    aw[7].pBufferInfo = &aiIn;
    aw[8].pBufferInfo = &params;
    aw[9].pImageInfo = &quadStorage;
    aw[10].pBufferInfo = &aiOut;
    aw[11].pImageInfo = &aiDen;
    aw[12].pBufferInfo = &aiIn;
    vkUpdateDescriptorSets(device_, 13, aw, 0, nullptr);
    VkDescriptorImageInfo aiCorrStorage{VK_NULL_HANDLE, aiCorrImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo aiCorrSampled{sampler_, aiCorrImage_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet fw[5] = {
        w(s.aiFixSet, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
        w(s.aiFixSet, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiFixSet, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiFixSet, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE),
        w(s.aiFixSet, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
    };
    fw[0].pBufferInfo = &params;
    fw[1].pImageInfo = &quadStorage;
    fw[2].pImageInfo = &aiDen;
    fw[3].pImageInfo = &aiCorrStorage;
    fw[4].pImageInfo = &aiCorrSampled;
    vkUpdateDescriptorSets(device_, 5, fw, 0, nullptr);
}

// ---------------------------------------------------------------------------
// Viewfinder
// ---------------------------------------------------------------------------

void VulkanEngine::setViewfinderWindow(ANativeWindow* window) {
    std::lock_guard<std::mutex> lock(windowMutex_);
    if (pendingWindow_) ANativeWindow_release(pendingWindow_);
    pendingWindow_ = window;
    if (pendingWindow_) ANativeWindow_acquire(pendingWindow_);
    windowChanged_ = true;
}

void VulkanEngine::applyPendingWindow() {
    ANativeWindow* next = nullptr;
    {
        std::lock_guard<std::mutex> lock(windowMutex_);
        if (!windowChanged_) return;
        next = pendingWindow_;
        pendingWindow_ = nullptr;
        windowChanged_ = false;
    }
    flushSubmits();
    {
        std::lock_guard<std::mutex> q(queueMutex_);
        vkQueueWaitIdle(queue_);
    }
    for (auto& s : slots_) s.vfReadbackPending = false;
    destroySwapchain();
    if (window_) ANativeWindow_release(window_);
    window_ = next; // already acquired in setViewfinderWindow
    cpuFallback_ = false;
    if (window_ && geom_.outW > 0 && !createSwapchain()) {
        VK_LOGW("Swapchain unavailable for viewfinder window — using CPU copy fallback");
        cpuFallback_ = true;
    }
}

bool VulkanEngine::createSwapchain() {
    if (!haveSwapchainExt_ || !window_) return false;
    VkAndroidSurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    sci.window = window_;
    if (vkCreateAndroidSurfaceKHR(instance_, &sci, nullptr, &surface_) != VK_SUCCESS) return false;
    VkBool32 supported = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(physical_, queueFamily_, surface_, &supported);
    if (!supported) { destroySwapchain(); return false; }

    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, surface_, &caps);
    uint32_t fc = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fc, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fc);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, surface_, &fc, formats.data());
    VkSurfaceFormatKHR chosen{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    for (auto f : formats) if (f.format == VK_FORMAT_R8G8B8A8_UNORM) { chosen = f; break; }
    if (chosen.format == VK_FORMAT_UNDEFINED)
        for (auto f : formats) if (f.format == VK_FORMAT_B8G8R8A8_UNORM) { chosen = f; break; }
    if (chosen.format == VK_FORMAT_UNDEFINED) { destroySwapchain(); return false; }
    swapRB_ = chosen.format == VK_FORMAT_B8G8R8A8_UNORM;

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) extent = {static_cast<uint32_t>(geom_.outW), static_cast<uint32_t>(geom_.outH)};
    bool sameSize = extent.width == static_cast<uint32_t>(geom_.outW) && extent.height == static_cast<uint32_t>(geom_.outH);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) || (!sameSize && !queueHasGraphics_)) {
        destroySwapchain();
        return false;
    }

    // FIFO: every frame is shown (MAILBOX silently replaced frames that
    // finished within one display refresh, which read as skipped motion).
    // Presentation runs on the submit thread, so FIFO never blocks the camera.
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;

    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = std::max(caps.minImageCount + 1, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = chosen.format;
    ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                          ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                            ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    if (vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_) != VK_SUCCESS) { destroySwapchain(); return false; }

    uint32_t ic = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &ic, nullptr);
    swapImages_.resize(ic);
    vkGetSwapchainImagesKHR(device_, swapchain_, &ic, swapImages_.data());
    swapRenderDone_.assign(ic, VK_NULL_HANDLE);
    for (auto& sem : swapRenderDone_) {
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(device_, &si, nullptr, &sem);
    }
    swapExtent_ = extent;
    swapchainStale_ = false;
    VK_LOGI("Viewfinder swapchain %ux%u, %u images, format %d, mode %d", extent.width, extent.height, ic, chosen.format, mode);
    return true;
}

void VulkanEngine::destroySwapchain() {
    if (!device_) return;
    if (swapchain_ || surface_) {
        flushSubmits();
        std::lock_guard<std::mutex> q(queueMutex_);
        vkQueueWaitIdle(queue_);
    }
    for (auto sem : swapRenderDone_) if (sem) vkDestroySemaphore(device_, sem, nullptr);
    swapRenderDone_.clear();
    swapImages_.clear();
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
    surface_ = VK_NULL_HANDLE;
}

void VulkanEngine::presentCpuFallback(Slot& s) {
    if (!s.vfReadbackPending || !window_) return;
    s.vfReadbackPending = false;
    if (!s.vfReadback.coherent) {
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = s.vfReadback.memory;
        r.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(device_, 1, &r);
    }
    ANativeWindow_setBuffersGeometry(window_, geom_.outW, geom_.outH, WINDOW_FORMAT_RGBA_8888);
    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(window_, &buf, nullptr) != 0) return;
    const auto* src = static_cast<const uint8_t*>(s.vfReadback.mapped);
    auto* dst = static_cast<uint8_t*>(buf.bits);
    int rows = std::min(buf.height, geom_.outH);
    size_t rowBytes = static_cast<size_t>(std::min(buf.width, geom_.outW)) * 4;
    for (int y = 0; y < rows; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * buf.stride * 4, src + static_cast<size_t>(y) * geom_.outW * 4, rowBytes);
    }
    ANativeWindow_unlockAndPost(window_);
}

// ---------------------------------------------------------------------------
// Per-frame
// ---------------------------------------------------------------------------

bool VulkanEngine::processFrame(const FrameInput& in, int* encoderSlot, int64_t* renderedTimestampNs) {
    if (renderedTimestampNs) *renderedTimestampNs = 0;
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!initialized_ || !in.raw) return false;
    startSubmitThread();
    auto t0 = Clock::now();

    Geometry g;
    g.rawW = in.params.rawInfo[0];
    g.rawH = in.params.rawInfo[1];
    g.stride = in.params.rawInfo[2];
    g.outW = in.params.outInfo[0];
    g.outH = in.params.outInfo[1];
    g.shadingFloats = in.shading ? static_cast<int>(in.shadingFloats) : 0;
    if (g.rawW <= 0 || g.rawH <= 0 || g.outW <= 0 || g.outH <= 0 || (g.outW & 1) || (g.outH & 1)) return false;
    if (in.rawSize > static_cast<size_t>(g.stride) * g.rawH) return false;
    if (!ensureResources(g)) return false;
    // AI noise reduction on/off: only between takes (it changes the frame timing).
    if (!encoderSlot) {
        const bool wantAi = (aiStrength_.load() > 0.0f && aiWorkerReady_.load() && aiModelFits(g)) ||
                            (experiments_.load() & kExpAiGpuOnly) != 0;
        if (wantAi != aiActive_ && !switchAiMode(wantAi)) VK_LOGW("AI noise reduction: switching %s failed", wantAi ? "on" : "off");
    }
    applyPendingWindow();
    if (swapchainStale_ && window_ && !cpuFallback_) {
        destroySwapchain();
        if (!createSwapchain()) cpuFallback_ = true;
    }

    int idx = nextSlot_;
    Slot& s = slots_[idx];
    {
        std::unique_lock<std::mutex> lk(encoderMutex_);
        if (!encoderCv_.wait_for(lk, std::chrono::milliseconds(250), [&] { return !s.encoderHold; })) {
            ++droppedFrames_;
            nextSlot_ = (nextSlot_ + 1) % kRingSize; // don't wedge on one stuck slot
            VK_LOGW("Frame dropped: encoder still holds slot %d", idx);
            return false;
        }
    }
    // At most two frames on the GPU: wait for the one before last, not just
    // for this slot's previous use (a third queued frame is pure latency).
    Slot& older = slots_[(idx + kRingSize - 2) % kRingSize];
    if (vkWaitForFences(device_, 1, &older.fence, VK_TRUE, kFenceTimeoutNs) != VK_SUCCESS ||
        vkWaitForFences(device_, 1, &s.fence, VK_TRUE, kFenceTimeoutNs) != VK_SUCCESS) {
        ++droppedFrames_;
        nextSlot_ = (nextSlot_ + 1) % kRingSize;
        VK_LOGW("Frame dropped: GPU still busy with slot %d", idx);
        return false;
    }
    auto tWait = Clock::now();
    if (recordingNow_ && !encoderSlot) recoverFrames_ = std::min(recoverFrames_, 24); // take ended: no recording back-off in preview
    recordingNow_ = encoderSlot != nullptr;
    readTimestamps(idx);
    presentCpuFallback(s);

    std::memcpy(s.raw.mapped, in.raw, in.rawSize);
    if (in.defects && in.defectCount) // ~600 pixels: a few µs
        repairRawDefects(in.raw, static_cast<uint8_t*>(s.raw.mapped), in.params.rawInfo[0], in.params.rawInfo[1],
                         in.params.rawInfo[2], in.defects, in.defectCount);
    if (in.shading && g.shadingFloats > 0) std::memcpy(s.shading.mapped, in.shading, sizeof(float) * g.shadingFloats);
    if (aiActive_) return processFrameAi(in, g, idx, encoderSlot, renderedTimestampNs, t0, tWait);
    s.renderFence = VK_NULL_HANDLE;
    if (renderedTimestampNs) *renderedTimestampNs = in.timestampNs;
    FrameParams params = in.params;
    params.flags[0] = encoderSlot ? 1 : 0;
    params.flags[1] = swapRB_ && swapchain_ ? 1 : 0;
    const bool vfPaused = vfPaused_;
    params.flags[2] = window_ && !vfPaused ? 1 : 0;
    if (!g.shadingFloats) { params.quadInfo[2] = 0; params.quadInfo[3] = 0; }
    if (nrThrottled_) {
        params.cleanFlags[1] = 0;
        params.noise[1] = 0.0f;
    }
    const bool temporal = params.cleanFlags[1] != 0;
    // HQ oversampled luma requested (flags.w bit 4) and available on this GPU / within budget.
    if (!hqSupported_ || hqThrottled_) params.flags[3] &= ~16;
    const bool hq = (params.flags[3] & 16) != 0;
    params.cleanFlags[2] = temporal && historyValid_ ? 1 : 0;
    alignRequested_ = temporal && params.cleanFlags[3] != 0;
    const bool wantAlign = params.cleanFlags[2] != 0 && params.cleanFlags[3] != 0 && !alignThrottled_;
    if (!wantAlign) params.cleanFlags[3] = 0;
    // The motion search runs every other frame; in between, clean reuses the
    // previous motion field (motion changes little over 1/24 s) — halves its
    // cost. The guard's first step stretches that to every 4th frame: the
    // reused field assumes steady motion, and where it doesn't hold, clean's
    // motion test blends less (more noise for a moment, no ghosting).
    const int forcedInterval = alignInterval_;
    const uint32_t alignEvery = forcedInterval > 0 ? static_cast<uint32_t>(forcedInterval) : (alignReduced_ ? 4u : 2u);
    const bool align = wantAlign && (!motionValid_ || (++alignTick_ % alignEvery) == 0);
    motionValid_ = wantAlign;
    std::memcpy(s.params.mapped, &params, sizeof(params));
    auto tCopy = Clock::now();

    const int repeat = repeatPass_, exps = experiments_;
    const int32_t npuCh = npuChannels_.load();
#if VESPER_NPU_FRAME_PATH
    const bool wantNpu = (exps & kExpNpuNr) != 0 && npuShadersAvailable();
#else
    (void)npuCh;
    const bool wantNpu = false;
#endif
    int packInIdx = -1;
    int packOutIdx = -1;
    int unpackOutIdx = -1;
    uint64_t curNpuFrameId = 0;
    if (wantNpu) {
        const uint32_t qw = static_cast<uint32_t>(g.rawW / 2), qh = static_cast<uint32_t>(g.rawH / 2);
        if (!npuBuffersReady_.load()) {
            // Allocate off the camera thread: never drainAll() / vkQueueWaitIdle() here.
            requestNpuBuffersAsync(qw, qh, npuCh);
        } else {
            curNpuFrameId = ++npuFrameId_;
            std::lock_guard<std::mutex> lk(npuMutex_);
            drainNpuResultsLocked();
            // Option (b): use an NPU output ONLY if its frameId matches this exact frame.
            // Any stale result from an earlier frame is discarded and counted as late —
            // never mix frame N's NPU output with frame M's quad/motion/history.
            for (int i = 0; i < kNpuBufCount; ++i) {
                if (npuOutBufs_[i].state != NpuOutState::Ready) continue;
                if (npuOutBufs_[i].frameId == curNpuFrameId && unpackOutIdx < 0) {
                    npuOutBufs_[i].state = NpuOutState::GpuUnpacking;
                    unpackOutIdx = i;
                } else {
                    npuOutBufs_[i].state = NpuOutState::Free;
                    npuOutBufs_[i].frameId = 0;
                    npuRunner_.recordLateFrame();
                }
            }
            if (unpackOutIdx < 0) {
                npuRunner_.recordLateFrame();
            }
            // Pick a free input + free output buffer to pack into. If none is free, skip packing.
            for (int i = 0; i < kNpuBufCount; ++i) {
                if (npuInBufs_[i].state == NpuInState::Free) { packInIdx = i; break; }
            }
            for (int i = 0; i < kNpuBufCount; ++i) {
                if (npuOutBufs_[i].state == NpuOutState::Free) { packOutIdx = i; break; }
            }
            if (packInIdx >= 0 && packOutIdx >= 0) {
                npuInBufs_[packInIdx].state = NpuInState::GpuPacking;
                npuInBufs_[packInIdx].frameId = curNpuFrameId;
            } else {
                packInIdx = -1;
                packOutIdx = -1;
            }
            if (unpackOutIdx >= 0) {
                // Spatial NR comes from the NPU path; keep TNR and hot-pixel repair
                // in clean.comp, with GPU chroma NR turned off.
                params.noise[1] = 0.0f;
                std::memcpy(s.params.mapped, &params, sizeof(params));
            }
        }
    }
    const bool useNpuUnpack = unpackOutIdx >= 0;
    const bool runNpuPack = packInIdx >= 0;
    // Experiments: pipeline variant.
    VkPipeline greenPipe = (exps & kExpHqExactShading) && greenExactPipe_ ? greenExactPipe_ : greenPipe_;
    constexpr uint32_t renderWgX = 16, renderWgY = 8; // render.comp workgroup
    constexpr uint32_t cleanWgX = 16, cleanWgY = 8;   // clean.comp workgroup
    VkCommandBuffer cb = s.cmd;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);

    // Host writes -> shader reads, and the previous frame's use of the shared
    // quad/viewfinder images -> this frame's writes.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);

    // Benchmark pass-cost probe: the pass runs again on the same inputs
    // (writing the same output), after a barrier so the two don't overlap.
    VkMemoryBarrier passDone{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    passDone.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    passDone.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    auto runPass = [&](int pass, const auto& dispatch) {
        dispatch();
        if (repeat != pass) return;
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             1, &passDone, 0, nullptr, 0, nullptr);
        dispatch();
    };

    const uint32_t q0 = static_cast<uint32_t>(idx) * kStamps;
    if (queryPool_) {
        vkCmdResetQueryPool(cb, queryPool_, q0, kStamps);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool_, q0);
    }
    runPass(0, [&] {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, unpackPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, unpackPipeLayout_, 0, 1, &s.unpackSet, 0, nullptr);
        uint32_t groups = static_cast<uint32_t>((g.rawW + 3) / 4);
        vkCmdDispatch(cb, (groups + 15) / 16, static_cast<uint32_t>((g.rawH / 2 + 7) / 8), 1);
    });

    VkImageMemoryBarrier quadReady = imageBarrier(quadImage_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                  VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &quadReady);
    if (hq) {
        // HQ luma detail per 32x16-quad tile (raw + quad image -> detail image).
        auto dispatchGreen = [&](VkPipeline pipe) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, greenPipeLayout_, 0, 1, &s.greenSet, 0, nullptr);
            // 32x16-quad tiles (green.comp), every variant.
            vkCmdDispatch(cb, static_cast<uint32_t>((g.rawW / 2 + 31) / 32), static_cast<uint32_t>((g.rawH / 2 + 15) / 16), 1);
        };
        // Probes 7/8: a partial HQ pass first (its output is overwritten).
        VkPipeline probe = repeat == 7 ? greenProbe1Pipe_ : (repeat == 8 ? greenProbe2Pipe_ : VK_NULL_HANDLE);
        if (probe) {
            dispatchGreen(probe);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 1, &passDone, 0, nullptr, 0, nullptr);
        }
        runPass(1, [&] { dispatchGreen(greenPipe); });
        VkImageMemoryBarrier detailReady = imageBarrier(greenImage_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &detailReady);
    }

    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 1);
    if (align) {
        // Motion field: 1/4-res luma of current + history, then a per-tile search.
        const uint32_t qw = static_cast<uint32_t>(g.rawW / 2), qh = static_cast<uint32_t>(g.rawH / 2);
        VkMemoryBarrier lowReady{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        lowReady.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        lowReady.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, alignPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, alignPipeLayout_, 0, 1, &s.alignSets[pingParity_], 0, nullptr);
        auto alignMode = [&](int32_t mode) {
            vkCmdPushConstants(cb, alignPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mode), &mode);
            if (mode == 0) vkCmdDispatch(cb, ((qw + 3) / 4 + 15) / 16, ((qh + 3) / 4 + 7) / 8, 1);
            else vkCmdDispatch(cb, (qw + 31) / 32, (qh + 31) / 32, 1); // one workgroup per tile
        };
        // Probes 5/6 repeat only the 1/4-res luma or only the search.
        runPass(2, [&] {
            alignMode(0);
            if (repeat == 5) {
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                     1, &passDone, 0, nullptr, 0, nullptr);
                alignMode(0);
            }
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 1, &lowReady, 0, nullptr, 0, nullptr);
            alignMode(1);
            if (repeat == 6) {
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                     1, &passDone, 0, nullptr, 0, nullptr);
                alignMode(1);
            }
        });
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             1, &lowReady, 0, nullptr, 0, nullptr);
    }

    if (runNpuPack) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, npuPackPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, npuPackPipeLayout_, 0, 1,
                                &s.npuPackSets[packInIdx], 0, nullptr);
        vkCmdPushConstants(cb, npuPackPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(npuCh), &npuCh);
        vkCmdDispatch(cb, (static_cast<uint32_t>(g.rawW / 2) + 15) / 16,
                      (static_cast<uint32_t>(g.rawH / 2) + 7) / 8, 1);
    }
    if (useNpuUnpack) {
        if (npuCleanNeedLayoutInit_.exchange(false)) {
            VkImageMemoryBarrier initBar = imageBarrier(npuCleanImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT,
                                                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &initBar);
        }
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, npuUnpackPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, npuUnpackPipeLayout_, 0, 1,
                                &s.npuUnpackSets[unpackOutIdx], 0, nullptr);
        vkCmdPushConstants(cb, npuUnpackPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(npuCh), &npuCh);
        vkCmdDispatch(cb, (static_cast<uint32_t>(g.rawW / 2) + 15) / 16,
                      (static_cast<uint32_t>(g.rawH / 2) + 7) / 8, 1);
        VkImageMemoryBarrier npuReadyBar = imageBarrier(npuCleanImage_.image, VK_ACCESS_SHADER_WRITE_BIT,
                                                        VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &npuReadyBar);
    }

    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 2);
    runPass(3, [&] {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cleanPipe_);
        VkDescriptorSet cset = useNpuUnpack ? s.npuCleanSets[pingParity_] : s.cleanSets[pingParity_];
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cleanPipeLayout_, 0, 1, &cset, 0, nullptr);
        vkCmdDispatch(cb, (static_cast<uint32_t>(g.rawW / 2) + cleanWgX - 1) / cleanWgX,
                      (static_cast<uint32_t>(g.rawH / 2) + cleanWgY - 1) / cleanWgY, 1);
    });

    VkImageMemoryBarrier cleanReady = imageBarrier(pingPong(pingParity_).image, VK_ACCESS_SHADER_WRITE_BIT,
                                                   VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &cleanReady);
    // This frame's result is next frame's history: just flip the parity (no copy).
    historyValid_ = temporal;

    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 3);
    runPass(4, [&] {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, renderPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, renderPipeLayout_, 0, 1, &s.renderSets[pingParity_], 0, nullptr);
        vkCmdDispatch(cb, (static_cast<uint32_t>(g.outW / 2) + renderWgX - 1) / renderWgX,
                      (static_cast<uint32_t>(g.outH / 2) + renderWgY - 1) / renderWgY, 1);
    });

    if (window_ && !vfPaused) {
        VkImageMemoryBarrier vfReady = imageBarrier(vfImage_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                    VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &vfReady);
        if (swapchain_) {
            // Copied to the swapchain on the submit thread (presentViewfinder).
        } else if (cpuFallback_) {
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {static_cast<uint32_t>(g.outW), static_cast<uint32_t>(g.outH), 1};
            vkCmdCopyImageToBuffer(cb, vfImage_.image, VK_IMAGE_LAYOUT_GENERAL, s.vfReadback.buffer, 1, &region);
            s.vfReadbackPending = true;
        }
    }

    // Device writes -> host reads (a fence alone doesn't make them visible).
    VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &toHost, 0, nullptr, 0, nullptr);
    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, q0 + 4);
    s.timed = queryPool_ != VK_NULL_HANDLE;
    vkEndCommandBuffer(cb);

    vkResetFences(device_, 1, &s.fence);
    {
        SubmitJob job;
        job.cb = cb;
        job.fence = s.fence;
        job.slot = idx;
        job.present = swapchain_ && window_ && !swapchainStale_ && !vfPaused;
        std::lock_guard<std::mutex> lk(submitMutex_);
        submitJobs_.push_back(job);
    }
    submitCv_.notify_one();

    if (encoderSlot) {
        std::lock_guard<std::mutex> lk(encoderMutex_);
        s.encoderHold = true;
        *encoderSlot = idx;
    }
    if (runNpuPack || useNpuUnpack) {
        // Record metadata on the slot; the submit thread submits to NpuRunner
        // ONLY after this slot's GPU fence signals (never right after recording).
        s.npuPackInIdx = packInIdx;
        s.npuPackOutIdx = packOutIdx;
        s.npuPackFrameId = curNpuFrameId;
        s.npuPackW = g.rawW / 2;
        s.npuPackH = g.rawH / 2;
        s.npuPackCh = npuCh;
        s.npuUnpackOutIdx = unpackOutIdx;
        s.npuPendingFence = true;
    }
    nextSlot_ = (nextSlot_ + 1) % kRingSize;
    pingParity_ ^= 1; // this frame's clean output is the next frame's history

    const double waitMs = std::chrono::duration<double, std::milli>(tWait - t0).count();
    accWaitMs_ += waitMs;
    maxWaitMs_ = std::max(maxWaitMs_, waitMs);
    accCopyMs_ += std::chrono::duration<double, std::milli>(tCopy - tWait).count();
    accSubmitMs_ += msSince(tCopy);
    if (++frameCount_ % 120 == 0) {
        VK_LOGI("Frame %llu: avg wait %.2fms, upload %.2fms, record+queue %.2fms (max wait %.1fms), dropped %llu, vf skipped %llu, vf hitches %llu (max gap %.1fms), vf=%s",
                static_cast<unsigned long long>(frameCount_), accWaitMs_ / 120, accCopyMs_ / 120, accSubmitMs_ / 120, maxWaitMs_,
                static_cast<unsigned long long>(droppedFrames_), static_cast<unsigned long long>(vfSkipped_.load()),
                static_cast<unsigned long long>(vfHitches_.exchange(0)), vfMaxGapMs_.exchange(0.0),
                swapchain_ ? "swapchain" : (cpuFallback_ ? "cpu-fallback" : "none"));
        if (timedFrames_ > 0) {
            std::string paused;
            if (alignThrottled_) paused += " align";
            else if (alignReduced_) paused += " align-rate(1/4)";
            if (hqThrottled_) paused += " HQ";
            if (nrThrottled_) paused += " NR";
            VK_LOGI("GPU per frame: unpack %.2fms, align %.2fms, clean %.2fms, render+present %.2fms = %.2fms (budget %.1fms)%s%s",
                    passMs_[0] / timedFrames_, passMs_[1] / timedFrames_, passMs_[2] / timedFrames_, passMs_[3] / timedFrames_,
                    gpuFrameMs_, frameBudgetMs_.load(), paused.empty() ? "" : ", guard paused:", paused.c_str());
            for (double& m : passMs_) m = 0;
            timedFrames_ = 0;
        }
        accWaitMs_ = accCopyMs_ = accSubmitMs_ = 0;
        maxWaitMs_ = 0;
    }
    return true;
}

// Reads the slot's previous-frame timestamps (its fence has signalled) and
// switches tile alignment off if the GPU can't keep up with the camera.
void VulkanEngine::readTimestamps(int slot) {
    reapCompletedNpuSlots();
    Slot& s = slots_[slot];
    if (!queryPool_ || !s.timed) return;
    s.timed = false;
    uint64_t t[kStamps];
    if (vkGetQueryPoolResults(device_, queryPool_, static_cast<uint32_t>(slot) * kStamps, kStamps, sizeof(t), t,
                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    for (uint32_t i = 0; i + 1 < kStamps; ++i) passMs_[i] += (t[i + 1] - t[i]) * timestampPeriodNs_ * 1e-6;
    ++timedFrames_;
    const double frameMs = (t[kStamps - 1] - t[0]) * timestampPeriodNs_ * 1e-6;
    gpuFrameMs_ = gpuFrameMs_ == 0 ? frameMs : 0.9 * gpuFrameMs_ + 0.1 * frameMs;
    // Frame rate not sustainable: over budget with every optional stage the
    // guard may pause already paused (or the guard off). Shown as a warning.
    // The guard is on when enabled in Settings, and always while recording
    // (a clip must never silently lose frames).
    const bool guard = guardEnabled_ || recordingNow_;
    const bool allPaused = (alignThrottled_ || !alignRequested_) && nrThrottled_ && (hqThrottled_ || !hqSupported_);
    overloaded_ = gpuFrameMs_ > 0.97 * frameBudgetMs_ && (!guard || allPaused);
    if (!guard) {
        if (alignThrottled_ || hqThrottled_ || nrThrottled_ || alignReduced_) {
            alignThrottled_ = hqThrottled_ = nrThrottled_ = alignReduced_ = false; // recording ended, guard is OFF
            graceFrames_ = 24;
        }
        return;
    }
    if (graceFrames_ > 0) {
        overBudgetFrames_ = underBudgetFrames_ = 0;
        if (--graceFrames_ == 0 && measuringStage_ >= 0) {
            const int k = measuringStage_;
            if (measuringRestore_) {
                // Restored under budget: (load after) - (load before) is the stage's real cost.
                stageCostMs_[k] = std::max(0.5, gpuFrameMs_ - costBeforeMs_);
                costReliable_[k] = true;
                VK_LOGI("Guard: re-enabled stage %d costs %.1f ms", k, stageCostMs_[k]);
            } else {
                // Saving measured while overloaded: the frame time is inflated
                // then, so it only stands in until a restore measures it.
                const double saved = std::max(0.5, costBeforeMs_ - gpuFrameMs_);
                if (!costReliable_[k]) stageCostMs_[k] = saved;
                VK_LOGI("Guard: paused stage %d saved %.1f ms", k, saved);
            }
            measuringStage_ = -1;
        }
        return;
    }
    // Sustained >85% of the frame interval means we are about to drop frames:
    // pause optional stages, cheapest-to-lose first (alignment at a quarter
    // of the frames, alignment, HQ, NR; the alignment steps are skipped when
    // alignment isn't in use, they'd save nothing).
    // A paused stage comes back after ~1 s when its measured cost fits under
    // the pause threshold, or — since a cost measured while overloaded (or
    // at another frame rate) tends to be too high — as a trial after ~3 s
    // whenever there is clear headroom. If a restored stage overflows again
    // it is paused (and re-measured) and the next try waits twice as long.
    const double budget = frameBudgetMs_;
    overBudgetFrames_ = gpuFrameMs_ > 0.85 * budget ? overBudgetFrames_ + 1 : 0;
    int next = nrThrottled_ ? 2 : (hqThrottled_ ? 1 : (alignThrottled_ ? 0 : (alignReduced_ ? 3 : -1))); // next stage to restore
    // While recording, a stage that comes back and goes again is visible in the
    // clip (HQ flapped 3x in 20 s on a hot phone, 3 Oct): restore only with a
    // wider gap below the pause line, and never sooner than 30 s after a flap.
    const bool rec = recordingNow_;
    const double restoreGap = rec ? 2.0 : 0.5;
    const int frames30s = static_cast<int>(30000.0 / budget);
    const bool fitsByCost = next >= 0 && gpuFrameMs_ + stageCostMs_[next] < 0.85 * budget - restoreGap;
    // Trial when the cost is only an (inflated) pause estimate and there is room below the pause line.
    const bool headroom = next >= 0 && !costReliable_[next] && gpuFrameMs_ < 0.85 * budget - 1.5 - (rec ? 1.5 : 0.0);
    underBudgetFrames_ = (fitsByCost || headroom) ? underBudgetFrames_ + 1 : 0;
    const int trialWait = rec ? std::max(3 * recoverFrames_, frames30s) : 3 * recoverFrames_;
    // Heat: no restores while the phone is warm (they would heat it again).
    const int heat = thermalLevel_;
    const bool fits = heat == 0 && (fitsByCost ? underBudgetFrames_ > recoverFrames_
                                               : (headroom && underBudgetFrames_ > trialWait));
    // Pauses the next optional stage in the usual order; false if all are
    // paused (or only NR is left and NR isn't allowed).
    auto pauseNext = [&](bool forHeat, bool allowNr = true) {
        int stage = -1;
        if (alignRequested_ && !alignReduced_ && !alignThrottled_) { alignReduced_ = true; stage = 3; }
        else if (alignRequested_ && !alignThrottled_) { alignThrottled_ = true; stage = 0; }
        else if (hqSupported_ && !hqThrottled_) { hqThrottled_ = true; stage = 1; }
        else if (!nrThrottled_ && allowNr) { nrThrottled_ = true; stage = 2; }
        if (stage < 0) return false;
        overBudgetFrames_ = underBudgetFrames_ = 0;
        if (forHeat) {
            VK_LOGW("Phone hot (heat level %d): paused stage %d (3 align 1/4 rate, 0 align, 1 HQ, 2 NR)", heat, stage);
            measuringStage_ = -1; // a heat step isn't an overload: nothing to learn about costs
        } else {
            VK_LOGW("GPU %.1fms over %.1fms budget: paused stage %d (3 align 1/4 rate, 0 align, 1 HQ, 2 NR)", gpuFrameMs_, budget, stage);
            if (stage == lastRestored_) { // flapping: back off (while recording at least 30 s, up to ~2 min)
                recoverFrames_ = rec ? std::min(std::max(recoverFrames_ * 2, frames30s), 4 * frames30s)
                                     : std::min(recoverFrames_ * 2, 24 * 60);
            }
            measuringStage_ = stage;
            measuringRestore_ = false;
            costBeforeMs_ = gpuFrameMs_;
        }
        graceFrames_ = 24; // let the timing settle (then measure what the pause saved)
        return true;
    };
    // Hot: one step at once, then one a minute while the forecast keeps
    // rising. The phone heats over minutes, so a step needs that long to
    // show. 15 s steps (0.14.0) had everything off 90 s into a take, and it
    // still reached "severe": the GPU is only part of the heat (sensor,
    // encoder, screen, charging), so quality must not be given away early.
    const int frames60s = static_cast<int>(60000.0 / budget);
    if (heat < 2) {
        thermalStepFrames_ = frames60s; // the first step on getting hot comes at once
        lastStepHeadroom_ = -1.0f;
    }
    if (heat >= 3) {
        // Severe: minimal processing at once, so the recording can go on.
        bool any = false;
        while (pauseNext(true)) any = true;
        if (any) return;
    } else if (heat == 2 && ++thermalStepFrames_ > frames60s) {
        thermalStepFrames_ = 0;
        const float h = thermalHeadroom_;
        if (h < 0.0f || lastStepHeadroom_ < 0.0f || h > lastStepHeadroom_ + 0.005f) {
            lastStepHeadroom_ = h;
            if (pauseNext(true, false)) return; // NR stays on until "severe"
        }
    }
    if (overBudgetFrames_ > 12) {
        overBudgetFrames_ = underBudgetFrames_ = 0;
        pauseNext(false);
    } else if (fits) {
        underBudgetFrames_ = 0;
        if (next == 2) nrThrottled_ = false;
        else if (next == 1) hqThrottled_ = false;
        else if (next == 0) alignThrottled_ = false;
        else alignReduced_ = false;
        lastRestored_ = next;
        measuringStage_ = next;
        measuringRestore_ = true;
        costBeforeMs_ = gpuFrameMs_;
        graceFrames_ = 24;
        VK_LOGI("GPU %.1fms + %.1fms fits the %.1fms budget: re-enabled stage %d", gpuFrameMs_, stageCostMs_[next], budget, next);
    }
}

void VulkanEngine::setFrameBudgetMs(double ms) {
    if (std::fabs(ms - frameBudgetMs_.load()) > 0.5) {
        // New frame rate: start from everything on, let the load settle
        // (~1 s), then pause only what this frame rate can't carry. No
        // decision carries over from the previous rate.
        if (alignThrottled_ || hqThrottled_ || nrThrottled_ || alignReduced_)
            VK_LOGI("Guard: frame rate changed (%.1f -> %.1f ms budget): all stages back on, re-checking", frameBudgetMs_.load(), ms);
        alignThrottled_ = hqThrottled_ = nrThrottled_ = alignReduced_ = false;
        for (bool& r : costReliable_) r = false;
        measuringStage_ = -1;
        overBudgetFrames_ = underBudgetFrames_ = 0;
        graceFrames_ = static_cast<int>(1000.0 / ms); // ~1 s at the new rate
        recoverFrames_ = 24;
        lastRestored_ = -1;
    }
    frameBudgetMs_ = ms;
}

void VulkanEngine::setBudgetGuard(bool enabled) {
    std::lock_guard<std::mutex> lock(frameMutex_);
    guardEnabled_ = enabled;
    if (!enabled) {
        alignThrottled_ = hqThrottled_ = nrThrottled_ = alignReduced_ = false;
        overBudgetFrames_ = underBudgetFrames_ = 0;
    }
}

const uint8_t* VulkanEngine::waitEncoderFrame(int slot, size_t* size) {
    if (slot < 0 || slot >= kRingSize) return nullptr;
    Slot& s = slots_[slot];
    // The camera thread won't reset this fence while encoderHold is set. With AI noise
    // reduction the P010 is written by a later submission (renderFence).
    VkFence f = s.renderFence ? s.renderFence : s.fence;
    if (vkWaitForFences(device_, 1, &f, VK_TRUE, 1'000'000'000ull) != VK_SUCCESS) return nullptr;
    if (!s.p010.coherent) {
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        r.memory = s.p010.memory;
        r.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(device_, 1, &r);
    }
    if (size) *size = static_cast<size_t>(geom_.outW) * geom_.outH * 3;
    return static_cast<const uint8_t*>(s.p010.mapped);
}

void VulkanEngine::releaseEncoderFrame(int slot) {
    if (slot < 0 || slot >= kRingSize) return;
    {
        std::lock_guard<std::mutex> lk(encoderMutex_);
        slots_[slot].encoderHold = false;
    }
    encoderCv_.notify_all();
}

// ---------------------------------------------------------------------------
// AI noise reduction (0.34.0, developer beta)
// ---------------------------------------------------------------------------
// Frame N's command buffer holds stage 1 of N (upload -> unpack -> HQ -> ai_pack
// into the slot's own quad / detail images and model-input buffer) and stage 2
// of N - kAiDelay (ai_apply if its NPU result arrived -> align -> clean ->
// render). The NPU worker (Kotlin, LiteRT) takes a slot once its fence signals
// and writes the slot's model output. A result that isn't there when its frame
// is rendered is "late": that frame takes the normal chroma NR instead.

namespace {
struct AiPush {
    float so[4];
    float quant[4];
    float model[4];
};
static_assert(sizeof(AiPush) == 48, "AiPush must match ai_common.glsl");
} // namespace

void VulkanEngine::waitGpuIdle() {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!device_) return;
    flushSubmits();
    std::lock_guard<std::mutex> q(queueMutex_);
    vkQueueWaitIdle(queue_);
}

bool VulkanEngine::aiModelFits(const Geometry& g) const {
    std::lock_guard<std::mutex> lk(aiMutex_);
    return aiModel_.width == g.rawW / 2 && aiModel_.height == g.rawH / 2 && aiPackPipe_ && aiApplyPipe_;
}

void VulkanEngine::setAiNr(float strength, const AiNrModel& model, bool workerReady) {
    {
        std::lock_guard<std::mutex> lk(aiMutex_);
        aiModel_ = model;
        aiStop_ = false;
    }
    aiStrength_ = std::clamp(strength, 0.0f, 1.0f);
    aiWorkerReady_ = workerReady;
    VK_LOGI("AI noise reduction: strength %.2f, model %dx%d, worker %s", strength, model.width, model.height,
            workerReady ? "ready" : "not ready");
}

void VulkanEngine::aiStopWorker() {
    {
        std::lock_guard<std::mutex> lk(aiMutex_);
        aiStop_ = true;
        aiAccepting_ = false;
        aiJobs_.clear();
    }
    aiCv_.notify_all();
}

VulkanEngine::AiStats VulkanEngine::aiStats() const {
    AiStats st;
    st.active = aiActive_;
    st.used = aiUsed_.load();
    st.late = aiLate_.load();
    st.done = aiDone_.load();
    st.lastMs = aiLastMs_.load();
    return st;
}

void* VulkanEngine::aiBuffer(int slot, int which, size_t* bytes) {
    std::lock_guard<std::mutex> lk(aiMutex_);
    if (slot < 0 || slot >= kRingSize || !aiAccepting_) return nullptr;
    Buffer& b = which == 0 ? slots_[slot].aiIn : slots_[slot].aiOut;
    if (bytes) *bytes = static_cast<size_t>(b.size);
    return b.mapped;
}

int VulkanEngine::aiNextJob(int timeoutMs, uint64_t* frameId, uint64_t* generation) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    std::unique_lock<std::mutex> lk(aiMutex_);
    for (;;) {
        if (!aiCv_.wait_until(lk, deadline, [&] { return aiStop_ || (aiAccepting_ && !aiJobs_.empty()); })) return -1;
        if (aiStop_ || !aiAccepting_) return -1;
        // Oldest first (0.35.3): after one slow frame the worker catches up instead of
        // skipping the frames waiting behind it (0.35.1 skipped them: late results came
        // in bursts of 3 and the grain popped back for ~0.12 s). Frames already shown
        // are retired (aiFrameId = 0) and dropped below.
        auto job = aiJobs_.front();
        aiJobs_.pop_front();
        Slot& s = slots_[job.first];
        // Wait for the frame's GPU work (polling: the camera thread may reset this
        // fence once the slot is reused, so never block in vkWaitForFences here).
        for (;;) {
            if (s.aiFrameId != job.second || !aiAccepting_ || aiStop_) break; // slot reused / AI off
            VkResult r = vkGetFenceStatus(device_, s.aiPackFence);
            if (r == VK_SUCCESS) {
                if (!s.aiIn.coherent) {
                    VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
                    mr.memory = s.aiIn.memory;
                    mr.size = VK_WHOLE_SIZE;
                    vkInvalidateMappedMemoryRanges(device_, 1, &mr);
                }
                aiBusySlot_ = job.first;
                if (frameId) *frameId = job.second;
                if (generation) *generation = aiGeneration_;
                return job.first;
            }
            if (r != VK_NOT_READY) break;
            if (Clock::now() > deadline) {
                // GPU still busy: keep the job (it stays first in line) for the next call.
                aiJobs_.push_front(job);
                return -1;
            }
            lk.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lk.lock();
        }
        if (Clock::now() > deadline) return -1;
    }
}

void VulkanEngine::aiJobDone(int slot, uint64_t frameId, double ms, bool ok) {
    {
        std::lock_guard<std::mutex> lk(aiMutex_);
        if (aiBusySlot_ == slot) aiBusySlot_ = -1;
        if (slot >= 0 && slot < kRingSize && ok && aiAccepting_) {
            Slot& s = slots_[slot];
            if (s.aiFrameId == frameId) {
                if (!s.aiOut.coherent) {
                    VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
                    mr.memory = s.aiOut.memory;
                    mr.size = VK_WHOLE_SIZE;
                    vkFlushMappedMemoryRanges(device_, 1, &mr);
                }
                s.aiReady = frameId;
            }
        }
    }
    if (ok) ++aiDone_;
    aiLastMs_ = ms;
    aiCv_.notify_all();
}

void VulkanEngine::destroyAiResources() {
    {
        // The worker must be done with the buffers before they go.
        std::unique_lock<std::mutex> lk(aiMutex_);
        aiAccepting_ = false;
        aiJobs_.clear();
        aiCv_.notify_all();
        aiCv_.wait_for(lk, std::chrono::seconds(5), [&] { return aiBusySlot_ < 0; });
        ++aiGeneration_;
        for (auto& s : slots_) { s.aiFrameId = 0; s.aiReady = 0; }
    }
    if (!device_) return;
    for (auto& s : slots_) {
        destroyImage(s.aiQuad);
        destroyImage(s.aiGreen);
        destroyBuffer(s.aiIn);
        destroyBuffer(s.aiOut);
        s.aiPacked = false;
        s.renderFence = VK_NULL_HANDLE;
    }
    destroyImage(aiDenImage_);
    destroyImage(aiCorrImage_);
    aiPending_.clear();
    aiActive_ = false;
}

// Camera thread, not recording: waits for the GPU, (de)allocates the per-slot
// images / buffers and rewrites the descriptors.
bool VulkanEngine::switchAiMode(bool on) {
    drainAll();
    destroyAiResources();
    historyValid_ = false;
    motionValid_ = false;
    // The two paths cost differently: stages the guard paused for one don't stay
    // paused for the other (0.35.0 kept HQ + alignment off after AI was switched off).
    alignThrottled_ = hqThrottled_ = nrThrottled_ = alignReduced_ = false;
    overBudgetFrames_ = underBudgetFrames_ = 0;
    measuringStage_ = -1;
    recoverFrames_ = 24;
    graceFrames_ = 48;
    if (!on) {
        for (auto& s : slots_) writeDescriptors(s);
        VK_LOGI("AI noise reduction: off (NPU results used %llu, late %llu since launch)",
                static_cast<unsigned long long>(aiUsed_.load()), static_cast<unsigned long long>(aiLate_.load()));
        return true;
    }
    const uint32_t qw = static_cast<uint32_t>(geom_.rawW / 2), qh = static_cast<uint32_t>(geom_.rawH / 2);
    const VkDeviceSize tensorBytes = static_cast<VkDeviceSize>(qw) * qh * 4; // NHWC int8, 4 channels
    bool ok = createImage(qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, aiDenImage_) &&
              createImage((qw + 3) / 4, (qh + 3) / 4, VK_FORMAT_R16G16B16A16_SFLOAT,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, aiCorrImage_);
    for (auto& s : slots_) {
        ok = ok &&
             createImage(qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, s.aiQuad) &&
             createImage(hqSupported_ ? qw : 1u, hqSupported_ ? qh : 1u, hqSupported_ ? hqFormat_ : VK_FORMAT_R16G16B16A16_SFLOAT,
                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, s.aiGreen) &&
             createBuffer(tensorBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, s.aiIn) &&    // CPU reads it
             createBuffer(tensorBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, s.aiOut);    // CPU writes it
    }
    if (!ok) {
        VK_LOGE("AI noise reduction: out of GPU memory");
        destroyAiResources();
        for (auto& s : slots_) writeDescriptors(s);
        return false;
    }
    for (auto& s : slots_) std::memset(s.aiOut.mapped, 0, static_cast<size_t>(tensorBytes));
    VkCommandBuffer cb = slots_[0].cmd;
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    std::vector<VkImageMemoryBarrier> bars;
    bars.push_back(imageBarrier(aiDenImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL));
    bars.push_back(imageBarrier(aiCorrImage_.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL));
    for (auto& s : slots_) {
        bars.push_back(imageBarrier(s.aiQuad.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL));
        bars.push_back(imageBarrier(s.aiGreen.image, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL));
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                         static_cast<uint32_t>(bars.size()), bars.data());
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    {
        std::lock_guard<std::mutex> q(queueMutex_);
        vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue_);
    }
    aiActive_ = true;
    for (auto& s : slots_) writeDescriptors(s);
    aiPending_.clear();
    {
        std::lock_guard<std::mutex> lk(aiMutex_);
        aiAccepting_ = true;
        aiStop_ = false; // after a camera restart (release() stopped the worker hand-off)
    }
    graceFrames_ = 48;
    VK_LOGI("AI noise reduction: on (%ux%u, %d slots, %.1f MB of buffers)", qw, qh, kRingSize,
            2.0 * kRingSize * tensorBytes / 1e6);
    return true;
}

bool VulkanEngine::processFrameAi(const FrameInput& in, const Geometry& g, int idx, int* encoderSlot, int64_t* renderedTs,
                                  Clock::time_point t0, Clock::time_point tWait) {
    Slot& s = slots_[idx];
    const uint32_t qw = static_cast<uint32_t>(g.rawW / 2), qh = static_cast<uint32_t>(g.rawH / 2);
    const bool vfPaused = vfPaused_;
    const float strength = aiStrength_.load();

    // ---- stage 1 parameters (this frame) ----
    FrameParams params = in.params;
    if (!g.shadingFloats) { params.quadInfo[2] = 0; params.quadInfo[3] = 0; }
    if (!hqSupported_ || hqThrottled_) params.flags[3] &= ~16;
    const bool hq = (params.flags[3] & 16) != 0;
    s.aiParams = params;
    s.timestampNs = in.timestampNs;
    s.aiS = in.aiNoiseS;
    s.aiO = in.aiNoiseO;
    std::memcpy(s.params.mapped, &params, sizeof(params));
    const bool gpuOnly = (experiments_.load() & kExpAiGpuOnly) != 0;
    AiNrModel model;
    bool pack;
    uint64_t frameId;
    {
        std::lock_guard<std::mutex> lk(aiMutex_);
        model = aiModel_;
        if (gpuOnly && (model.width != static_cast<int>(qw) || model.height != static_cast<int>(qh))) {
            model = AiNrModel{}; // GPU A/B without a model: zero grain, typical quantisation
            model.width = static_cast<int>(qw);
            model.height = static_cast<int>(qh);
            model.inScale = 24.0f / 127.0f;
            model.outScale = 1.0f / 127.0f;
        }
        frameId = ++aiFrameCounter_;
        s.aiFrameId = frameId; // before the fence is reset: a worker still polling it lets go
        s.aiReady = 0;
        for (auto it = aiJobs_.begin(); it != aiJobs_.end();) it = it->first == idx ? aiJobs_.erase(it) : it + 1;
        pack = gpuOnly ? in.aiNoiseS > 0.0f
                       : strength > 0.0f && aiWorkerReady_.load() && aiBusySlot_ != idx && in.aiNoiseS > 0.0f;
    }
    s.aiPacked = pack;

    // ---- stage 2 (frame kAiDelay calls ago) ----
    int m = -1;
    if (static_cast<int>(aiPending_.size()) >= kAiDelay) {
        m = aiPending_.front();
        aiPending_.pop_front();
    }
    bool useAi = false, align = false, temporal = false;
    if (m >= 0) {
        Slot& ms = slots_[m];
        {
            std::unique_lock<std::mutex> lk(aiMutex_);
            if (!gpuOnly && ms.aiPacked && ms.aiFrameId != 0 && ms.aiReady != ms.aiFrameId && aiBusySlot_ == m) {
                // The NPU is on exactly this frame right now: a short wait usually saves it.
                aiCv_.wait_for(lk, std::chrono::milliseconds(kAiLateWaitMs),
                               [&] { return ms.aiReady == ms.aiFrameId || aiBusySlot_ != m; });
            }
            useAi = gpuOnly ? ms.aiPacked
                            : ms.aiPacked && ms.aiFrameId != 0 && ms.aiReady == ms.aiFrameId && strength > 0.0f;
            ms.aiFrameId = 0; // shown: a result that comes now is no use (the worker drops it)
        }
        if (ms.aiPacked && !gpuOnly) ++(useAi ? aiUsed_ : aiLate_);
        FrameParams p = ms.aiParams;
        p.flags[0] = encoderSlot ? 1 : 0;
        p.flags[1] = swapRB_ && swapchain_ ? 1 : 0;
        p.flags[2] = window_ && !vfPaused ? 1 : 0;
        if (nrThrottled_) {
            p.cleanFlags[1] = 0;
            p.noise[1] = 0.0f;
        }
        if (useAi) p.noise[1] = 0.0f; // the model replaces the GPU chroma NR
        temporal = p.cleanFlags[1] != 0;
        p.cleanFlags[2] = temporal && historyValid_ ? 1 : 0;
        alignRequested_ = temporal && p.cleanFlags[3] != 0;
        const bool wantAlign = p.cleanFlags[2] != 0 && p.cleanFlags[3] != 0 && !alignThrottled_;
        if (!wantAlign) p.cleanFlags[3] = 0;
        const int forcedInterval = alignInterval_;
        const uint32_t alignEvery = forcedInterval > 0 ? static_cast<uint32_t>(forcedInterval) : (alignReduced_ ? 4u : 2u);
        align = wantAlign && (!motionValid_ || (++alignTick_ % alignEvery) == 0);
        motionValid_ = wantAlign;
        std::memcpy(ms.params.mapped, &p, sizeof(p)); // stage 1 of frame m is done (fence waited)
    }
    auto tCopy = Clock::now();

    // Two submissions: stage 1 (s.aiCmd, fence aiPackFence: the NPU worker starts as
    // soon as it signals) and stage 2 (s.cmd, fence s.fence).
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT;
    VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    VkCommandBuffer cb = s.aiCmd;
    vkResetCommandBuffer(cb, 0);
    vkBeginCommandBuffer(cb, &bi);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkMemoryBarrier passDone{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    passDone.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    passDone.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    auto computeBarrier = [&] {
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                             1, &passDone, 0, nullptr, 0, nullptr);
    };
    const uint32_t q0 = static_cast<uint32_t>(idx) * kStamps;
    if (queryPool_) {
        vkCmdResetQueryPool(cb, queryPool_, q0, kStamps);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool_, q0);
    }
    auto aiPush = [&](float so, float sO) {
        AiPush pc{{so, sO, gpuOnly ? 1.0f : strength, 0.0f},
                  {model.inScale, model.inZeroPoint, model.outScale, model.outZeroPoint},
                  {model.grainScale, model.hpMax, model.zMax, 0.0f}};
        return pc;
    };

    // Stage 1: this frame's quad, HQ detail and model input.
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, unpackPipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, unpackPipeLayout_, 0, 1, &s.unpackSet, 0, nullptr);
    {
        uint32_t groups = static_cast<uint32_t>((g.rawW + 3) / 4);
        vkCmdDispatch(cb, (groups + 15) / 16, static_cast<uint32_t>((g.rawH / 2 + 7) / 8), 1);
    }
    computeBarrier();
    if (hq) {
        VkPipeline greenPipe = (experiments_ & kExpHqExactShading) && greenExactPipe_ ? greenExactPipe_ : greenPipe_;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, greenPipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, greenPipeLayout_, 0, 1, &s.greenSet, 0, nullptr);
        vkCmdDispatch(cb, (qw + 31) / 32, (qh + 15) / 16, 1);
    }
    if (pack) {
        AiPush pc = aiPush(in.aiNoiseS, in.aiNoiseO);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiPackPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiPackPipeLayout_, 0, 1, &s.aiPackSet, 0, nullptr);
        vkCmdPushConstants(cb, aiPackPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cb, (qw + 15) / 16, (qh + 7) / 8, 1);
    }
    computeBarrier();
    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 1);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(cb);
    const VkCommandBuffer stage1Cb = cb;

    // Stage 2: the delayed frame.
    cb = s.cmd;
    vkResetCommandBuffer(cb, 0);
    vkBeginCommandBuffer(cb, &bi);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    if (m >= 0) {
        Slot& ms = slots_[m];
        if (useAi) {
            AiPush pc = aiPush(ms.aiS, ms.aiO);
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiApplyPipe_);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiApplyPipeLayout_, 0, 1, &ms.aiApplySet, 0, nullptr);
            vkCmdPushConstants(cb, aiApplyPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cb, (qw + 15) / 16, (qh + 7) / 8, 1);
            computeBarrier();
            // Keep the camera's local average: per 4x4 block mean(camera - AI), added back interpolated.
            const uint32_t bw = (qw + 3) / 4, bh = (qh + 3) / 4;
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiCorrPipe_);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiFixPipeLayout_, 0, 1, &ms.aiFixSet, 0, nullptr);
            vkCmdPushConstants(cb, aiFixPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cb, (bw + 15) / 16, (bh + 7) / 8, 1);
            computeBarrier();
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, aiFixPipe_);
            vkCmdDispatch(cb, (qw + 15) / 16, (qh + 7) / 8, 1);
            computeBarrier();
        }
        if (align) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, alignPipe_);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, alignPipeLayout_, 0, 1, &ms.alignSets[pingParity_], 0, nullptr);
            for (int32_t mode = 0; mode < 2; ++mode) {
                vkCmdPushConstants(cb, alignPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mode), &mode);
                if (mode == 0) vkCmdDispatch(cb, ((qw + 3) / 4 + 15) / 16, ((qh + 3) / 4 + 7) / 8, 1);
                else vkCmdDispatch(cb, (qw + 31) / 32, (qh + 31) / 32, 1);
                computeBarrier();
            }
        }
        if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 2);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cleanPipe_);
        VkDescriptorSet cset = useAi ? ms.aiCleanSets[pingParity_] : ms.cleanSets[pingParity_];
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cleanPipeLayout_, 0, 1, &cset, 0, nullptr);
        vkCmdDispatch(cb, (qw + 15) / 16, (qh + 7) / 8, 1);
        computeBarrier();
        historyValid_ = temporal;
        if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 3);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, renderPipe_);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, renderPipeLayout_, 0, 1, &ms.renderSets[pingParity_], 0, nullptr);
        vkCmdDispatch(cb, (static_cast<uint32_t>(g.outW / 2) + 15) / 16, (static_cast<uint32_t>(g.outH / 2) + 7) / 8, 1);
        if (window_ && !vfPaused) {
            VkImageMemoryBarrier vfReady = imageBarrier(vfImage_.image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                        VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &vfReady);
            if (!swapchain_ && cpuFallback_) {
                VkBufferImageCopy region{};
                region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                region.imageExtent = {static_cast<uint32_t>(g.outW), static_cast<uint32_t>(g.outH), 1};
                vkCmdCopyImageToBuffer(cb, vfImage_.image, VK_IMAGE_LAYOUT_GENERAL, s.vfReadback.buffer, 1, &region);
                s.vfReadbackPending = true;
            }
        }
    } else if (queryPool_) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool_, q0 + 3);
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &toHost, 0, nullptr, 0, nullptr);
    if (queryPool_) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool_, q0 + 4);
    s.timed = queryPool_ != VK_NULL_HANDLE;
    vkEndCommandBuffer(cb);

    VkFence fences[2] = {s.aiPackFence, s.fence};
    vkResetFences(device_, 2, fences);
    s.renderFence = VK_NULL_HANDLE;
    if (m >= 0) slots_[m].renderFence = s.fence; // frame m's P010 is ready when this submission is
    {
        SubmitJob first;
        first.cb = stage1Cb;
        first.fence = s.aiPackFence;
        first.slot = idx;
        SubmitJob job;
        job.cb = cb;
        job.fence = s.fence;
        job.slot = idx;
        job.present = m >= 0 && swapchain_ && window_ && !swapchainStale_ && !vfPaused;
        std::lock_guard<std::mutex> lk(submitMutex_);
        submitJobs_.push_back(first);
        submitJobs_.push_back(job);
    }
    submitCv_.notify_one();
    if (pack && !gpuOnly) {
        {
            std::lock_guard<std::mutex> lk(aiMutex_);
            aiJobs_.emplace_back(idx, frameId);
        }
        aiCv_.notify_all();
    }
    aiPending_.push_back(idx);

    if (encoderSlot) {
        *encoderSlot = -1;
        if (m >= 0) {
            std::lock_guard<std::mutex> lk(encoderMutex_);
            slots_[m].encoderHold = true;
            *encoderSlot = m;
        }
    }
    if (renderedTs) *renderedTs = m >= 0 ? slots_[m].timestampNs : 0;
    nextSlot_ = (nextSlot_ + 1) % kRingSize;
    if (m >= 0) pingParity_ ^= 1;

    const double waitMs = std::chrono::duration<double, std::milli>(tWait - t0).count();
    accWaitMs_ += waitMs;
    maxWaitMs_ = std::max(maxWaitMs_, waitMs);
    accCopyMs_ += std::chrono::duration<double, std::milli>(tCopy - tWait).count();
    accSubmitMs_ += msSince(tCopy);
    if (++frameCount_ % 120 == 0) {
        VK_LOGI("Frame %llu (AI NR): avg wait %.2fms, upload %.2fms, record+queue %.2fms, dropped %llu, GPU %.2fms (budget %.1fms); "
                "NPU results used %llu, late %llu, last %.1fms",
                static_cast<unsigned long long>(frameCount_), accWaitMs_ / 120, accCopyMs_ / 120, accSubmitMs_ / 120,
                static_cast<unsigned long long>(droppedFrames_), gpuFrameMs_, frameBudgetMs_.load(),
                static_cast<unsigned long long>(aiUsed_.load()), static_cast<unsigned long long>(aiLate_.load()), aiLastMs_.load());
        for (double& v : passMs_) v = 0;
        timedFrames_ = 0;
        accWaitMs_ = accCopyMs_ = accSubmitMs_ = 0;
        maxWaitMs_ = 0;
    }
    return true;
}

} // namespace vesper
