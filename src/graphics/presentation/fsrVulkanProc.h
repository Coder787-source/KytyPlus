#pragma once

#include "graphics/host_gpu/vulkanCommon.h"
#include <string_view>

namespace Libs::Graphics {
// SDK 1.1.3 checks physical-device dedicated-allocation support but calls
// the KHR spelling unconditionally. Vulkan 1.1+ provides the identical core
// command even when the promoted extension was not explicitly enabled.
inline VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FsrDeviceProc(VkDevice device, const char* name) {
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    if (!get || !name) return nullptr;
    auto proc = get(device, name);
    if (!proc && std::string_view(name) == "vkGetBufferMemoryRequirements2KHR") {
        proc = get(device, "vkGetBufferMemoryRequirements2");
    }
    if (!proc && std::string_view(name) == "vkGetImageMemoryRequirements2KHR") {
        proc = get(device, "vkGetImageMemoryRequirements2");
    }
    return proc;
}
} // namespace Libs::Graphics
