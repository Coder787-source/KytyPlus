#include "graphics/presentation/fsr31Upscaler.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#if defined(KYTY_HAS_FSR31)
#include "graphics/presentation/fsrVulkanProc.h"
#include <SDL3/SDL.h>
// The pinned 1.1.3 SDK's export declaration is Windows-specific. We resolve all
// entry points through SDL, so the declaration needs no export attribute on Unix.
#if !defined(_WIN32)
#define __declspec(x)
#endif
#include <ffx_api/ffx_upscale.h>
#include <ffx_api/vk/ffx_api_vk.h>
#if !defined(_WIN32)
#undef __declspec
#endif
#endif

namespace Libs::Graphics {
#if defined(KYTY_HAS_FSR31)
namespace {
bool ImageValid(const VulkanImage* image, vk::ImageUsageFlagBits usage, vk::ImageLayout layout) {
    return image && image->image && image->image_type == vk::ImageType::e2D &&
           image->extent.width && image->extent.height && image->extent.depth == 1 &&
           image->layers == 1 && image->mip_levels == 1 && image->samples == 1 &&
           static_cast<bool>(image->usage & usage) && image->state.layout == layout &&
           image->subresource_states.empty();
}
bool SameExtent(const VulkanImage* a, const VulkanImage* b) {
    return a && b && a->extent.width == b->extent.width && a->extent.height == b->extent.height;
}
bool Readable(const VulkanImage* image) {
    return ImageValid(image, vk::ImageUsageFlagBits::eSampled, vk::ImageLayout::eShaderReadOnlyOptimal);
}
bool Validate(const Fsr31FrameInputs& in) {
    if (!in.verified || !Readable(in.color) || !Readable(in.depth) || !Readable(in.motion) ||
        !ImageValid(in.output, vk::ImageUsageFlagBits::eStorage, vk::ImageLayout::eGeneral) ||
        !static_cast<bool>(in.output->usage & vk::ImageUsageFlagBits::eTransferSrc) ||
        !SameExtent(in.color, in.depth) || !SameExtent(in.color, in.motion) ||
        in.output->extent.width < in.color->extent.width || in.output->extent.height < in.color->extent.height ||
        in.output->format != (in.hdr ? vk::Format::eR16G16B16A16Sfloat : vk::Format::eR8G8B8A8Unorm) ||
        (in.color->format != vk::Format::eR8G8B8A8Unorm && in.color->format != vk::Format::eR16G16B16A16Sfloat) ||
        (in.depth->format != vk::Format::eR32Sfloat && in.depth->format != vk::Format::eD32Sfloat) ||
        (in.motion->format != vk::Format::eR16G16Sfloat && in.motion->format != vk::Format::eR32G32Sfloat)) return false;
    if ((in.exposure && (!Readable(in.exposure) || in.exposure->extent.width != 1 || in.exposure->extent.height != 1)) ||
        (in.reactive && (!Readable(in.reactive) || !SameExtent(in.reactive, in.color))) ||
        (in.composition && (!Readable(in.composition) || !SameExtent(in.composition, in.color)))) return false;
    for (const auto* src : {in.color, in.depth, in.motion, in.exposure, in.reactive, in.composition}) {
        if (src && (src->image == in.output->image ||
                    ffxApiGetSurfaceFormatVK(static_cast<VkFormat>(src->format)) == FFX_API_SURFACE_FORMAT_UNKNOWN)) return false;
    }
    for (float v : {in.jitter_x, in.jitter_y, in.motion_scale_x, in.motion_scale_y,
                    in.frame_time_ms, in.pre_exposure, in.camera_near, in.camera_far,
                    in.vertical_fov, in.meters_per_unit}) if (!std::isfinite(v)) return false;
    return std::abs(in.jitter_x) <= 1.0f && std::abs(in.jitter_y) <= 1.0f &&
           in.motion_scale_x != 0.0f && in.motion_scale_y != 0.0f &&
           in.frame_time_ms > 0.0f && in.pre_exposure > 0.0f && in.camera_near > 0.0f &&
           in.camera_far > in.camera_near && in.vertical_fov > 0.0f && in.vertical_fov < 3.141593f &&
           in.meters_per_unit > 0.0f;
}
FfxApiResource Resource(const VulkanImage* image, bool write = false) {
    if (!image) return {};
    VkImageCreateInfo info {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = static_cast<VkFormat>(image->format);
    info.extent = {image->extent.width, image->extent.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = static_cast<VkImageUsageFlags>(image->usage);
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    const auto handle = static_cast<VkImage>(image->image);
    return ffxApiGetResourceVK(reinterpret_cast<void*>(handle),
        ffxApiGetImageResourceDescriptionVK(handle, info, write ? FFX_API_RESOURCE_USAGE_UAV : 0),
        write ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ);
}
} // namespace
#endif

struct Fsr31Upscaler::Impl {
    std::atomic_bool history_reset {true};
#if defined(KYTY_HAS_FSR31)
    SDL_SharedObject* module = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    ffxContext context = nullptr;
    GraphicContext* graphics = nullptr;
    vk::Device device = nullptr;
    vk::Semaphore producer_semaphore = nullptr;
    uint64_t last_tick = 0;
    uint64_t version = 0;
    uint32_t rw = 0, rh = 0, ow = 0, oh = 0, flags = 0;
    bool attempted = false;
    bool disabled = false;

    ~Impl() {
        // Presenter is destroyed before the render context and Vulkan device.
        // The owner must have stopped producers before destroying the presenter.
        if (context && graphics && graphics->device == device && device) {
            Common::LockGuard queue_lock(graphics->queue_mutex);
            (void)device.waitIdle();
            destroy(&context, nullptr);
        }
        if (module) SDL_UnloadObject(module);
    }
    bool Load() {
        if (attempted) return version != 0;
        attempted = true;
        // Only an explicitly supplied absolute path or the application-local
        // Vulkan provider is loaded. Never search arbitrary working directories.
        std::filesystem::path path;
        if (const char* env = std::getenv("KYTY_FSR31_UPSCALER_LIBRARY"); env && *env) {
            path = std::filesystem::u8path(env);
            if (!path.is_absolute()) return false;
        } else {
            const char* base = SDL_GetBasePath();
            if (!base) return false;
            path = std::filesystem::u8path(base);
#if defined(_WIN32)
            path /= "amd_fidelityfx_vk.dll";
#elif defined(__APPLE__)
            path /= "libamd_fidelityfx_vk.dylib";
#else
            path /= "libamd_fidelityfx_vk.so";
#endif
        }
        const auto utf8 = path.u8string();
        module = SDL_LoadObject(reinterpret_cast<const char*>(utf8.c_str()));
        if (!module) return false;
        create = reinterpret_cast<PfnFfxCreateContext>(SDL_LoadFunction(module, "ffxCreateContext"));
        destroy = reinterpret_cast<PfnFfxDestroyContext>(SDL_LoadFunction(module, "ffxDestroyContext"));
        query = reinterpret_cast<PfnFfxQuery>(SDL_LoadFunction(module, "ffxQuery"));
        dispatch = reinterpret_cast<PfnFfxDispatch>(SDL_LoadFunction(module, "ffxDispatch"));
        if (!create || !destroy || !query || !dispatch) return false;
        std::array<uint64_t, 32> ids {};
        std::array<const char*, 32> names {};
        uint64_t count = ids.size();
        ffxQueryDescGetVersions versions {};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        versions.outputCount = &count;
        versions.versionIds = ids.data();
        versions.versionNames = names.data();
        if (query(nullptr, &versions.header) != FFX_API_RETURN_OK) return false;
        for (size_t i = 0; i < std::min<uint64_t>(count, ids.size()); ++i) {
            if (names[i] && std::strcmp(names[i], "3.1.3") == 0) { version = ids[i]; break; }
        }
        return version != 0;
    }
    bool EnsureContext(GraphicContext& gfx, const Fsr31FrameInputs& in) {
        const uint32_t new_flags = (in.hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : 0) |
            (in.reverse_depth ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0) |
            (in.motion_contains_jitter ? FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0) |
            (!in.exposure ? FFX_UPSCALE_ENABLE_AUTO_EXPOSURE : 0);
        if (context && rw == in.color->extent.width && rh == in.color->extent.height &&
            ow == in.output->extent.width && oh == in.output->extent.height && flags == new_flags) return true;
        if (context) { destroy(&context, nullptr); context = nullptr; }
        graphics = &gfx; device = gfx.device;
        rw = in.color->extent.width; rh = in.color->extent.height;
        ow = in.output->extent.width; oh = in.output->extent.height; flags = new_flags;
        ffxOverrideVersion select {};
        select.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        select.versionId = version;
        ffxCreateBackendVKDesc backend {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        backend.header.pNext = &select.header;
        backend.vkDevice = static_cast<VkDevice>(gfx.device);
        backend.vkPhysicalDevice = static_cast<VkPhysicalDevice>(gfx.physical_device);
        backend.vkDeviceProcAddr = FsrDeviceProc;
        if (!FsrDeviceProc(backend.vkDevice, "vkGetBufferMemoryRequirements2KHR") ||
            !FsrDeviceProc(backend.vkDevice, "vkGetImageMemoryRequirements2KHR")) {
            disabled = true;
            return false;
        }
        ffxCreateContextDescUpscale desc {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        desc.header.pNext = &backend.header;
        desc.flags = flags;
        desc.maxRenderSize = {rw, rh};
        desc.maxUpscaleSize = {ow, oh};
        const auto result = create(&context, &desc.header, nullptr);
        if (result != FFX_API_RETURN_OK || !context) {
            disabled = true;
            context = nullptr; // SDK failure does not establish a valid context.
            LOGF("FSR 3.1.3 context creation failed (%u); fallback enabled\n", result);
            return false;
        }
        history_reset = true;
        return true;
    }
#endif
};

Fsr31Upscaler::Fsr31Upscaler() : m_impl(std::make_unique<Impl>()) {}
Fsr31Upscaler::~Fsr31Upscaler() = default;
bool Fsr31Upscaler::CanAttempt() {
#if defined(KYTY_HAS_FSR31)
    return !m_impl->disabled && m_impl->Load();
#else
    return false;
#endif
}
void Fsr31Upscaler::InvalidateHistory() noexcept { m_impl->history_reset = true; }

Fsr31Upscaler::Result Fsr31Upscaler::Dispatch(CommandBuffer& producer, const Fsr31FrameInputs& in, float sharpness) {
#if !defined(KYTY_HAS_FSR31)
    (void)producer; (void)in; (void)sharpness;
    return Result::Unavailable;
#else
    auto& state = *m_impl;
    if (state.disabled || producer.IsInvalid() || !Validate(in) || !std::isfinite(sharpness)) {
        state.history_reset = true;
        return Result::Unavailable;
    }
    auto& gfx = producer.GetGraphics();
    const auto limit = gfx.GetPhysicalDeviceProperties().limits.maxImageDimension2D;
    if (!gfx.device || !gfx.physical_device || in.output->extent.width > limit || in.output->extent.height > limit ||
        (state.device && state.device != gfx.device) || !state.Load()) return Result::Unavailable;
    const auto out_features = gfx.GetFormatProperties(in.output->format).optimalTilingFeatures;
    const auto required = vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eTransferSrc;
    if ((out_features & required) != required) return Result::Unavailable;
    auto& scheduler = producer.GetContext().GetCommandScheduler();
    const auto semaphore = scheduler.GetMasterSemaphore().Handle();
    const auto tick = scheduler.CurrentTick();
    // A context has one ordered history. Do not reuse it from another producer or
    // another dispatch in the same unsubmitted command buffer. Wait only when an
    // earlier dispatch actually exists, so resources are not modified in flight.
    if (state.last_tick) {
        if (state.producer_semaphore != semaphore || tick <= state.last_tick) return Result::Unavailable;
        scheduler.Wait(state.last_tick);
    }
    if (!state.EnsureContext(gfx, in)) return Result::Unavailable;
    ffxDispatchDescUpscale desc {};
    desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    desc.commandList = reinterpret_cast<void*>(static_cast<VkCommandBuffer>(producer.Handle()));
    desc.color = Resource(in.color); desc.depth = Resource(in.depth); desc.motionVectors = Resource(in.motion);
    desc.exposure = Resource(in.exposure); desc.reactive = Resource(in.reactive);
    desc.transparencyAndComposition = Resource(in.composition); desc.output = Resource(in.output, true);
    desc.jitterOffset = {in.jitter_x, in.jitter_y};
    desc.motionVectorScale = {in.motion_scale_x, in.motion_scale_y};
    desc.renderSize = {state.rw, state.rh}; desc.upscaleSize = {state.ow, state.oh};
    desc.enableSharpening = sharpness > 0.0f; desc.sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    desc.frameTimeDelta = in.frame_time_ms; desc.preExposure = in.pre_exposure;
    const bool pending_reset = state.history_reset.exchange(false, std::memory_order_acq_rel);
    desc.reset = in.reset_history || pending_reset;
    // FSR takes the planes in device-depth order, including inverted Z.
    desc.cameraNear = in.reverse_depth ? in.camera_far : in.camera_near;
    desc.cameraFar = in.reverse_depth ? in.camera_near : in.camera_far;
    desc.cameraFovAngleVertical = in.vertical_fov; desc.viewSpaceToMetersFactor = in.meters_per_unit;
    const auto result = state.dispatch(&state.context, &desc.header);
    state.last_tick = tick; state.producer_semaphore = semaphore;
    scheduler.GetDynamicState().Invalidate();
    if (result != FFX_API_RETURN_OK) {
        state.disabled = true; state.history_reset = true;
        LOGF("FSR 3.1.3 dispatch failed (%u); disabling temporal backend\n", result);
        return Result::DispatchError;
    }
    return Result::Success;
#endif
}
} // namespace Libs::Graphics
