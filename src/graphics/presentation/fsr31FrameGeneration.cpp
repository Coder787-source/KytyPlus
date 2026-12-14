#include "graphics/presentation/fsr31FrameGeneration.h"
#include "common/logging/log.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cctype>
#include <string>
#include <filesystem>
#include <string_view>
#include <fmt/format.h>
#if defined(KYTY_HAS_FSR31)
#include <SDL3/SDL.h>
#if defined(KYTY_FFX_NATIVE_24)
#include <ffx_framegeneration.h>
#include <vk/ffx_api_vk.h>
#else
#include <ffx_api/ffx_framegeneration.h>
#include <ffx_api/vk/ffx_api_vk.h>
#endif
#endif
namespace Libs::Graphics {
namespace {
std::atomic_bool requested {[] {
    const char* value = std::getenv("KYTY_FSR3_FG");
    return value && std::string_view(value) == "1";
}()};
void Report(std::string_view text) {
    Log::WriteToConsoleAndLog(fmt::format("FSR 3.1 frame generation: {}\n", text));
}
}
bool FrameGenerationRequested() noexcept {
#if defined(KYTY_HAS_FSR31)
    return requested.load(std::memory_order_relaxed);
#else
    return false;
#endif
}
bool FrameGenerationLowCadence() noexcept {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_FSR3_FG_LOW_CADENCE");
        return value && std::string_view(value) == "1";
    }();
    return enabled;
}
void ToggleFrameGeneration() {
#if defined(KYTY_HAS_FSR31)
    const bool enabled = !requested.load(std::memory_order_relaxed);
    requested.store(enabled, std::memory_order_relaxed);
    Report(enabled ? "requested (F9)" : "disabled (F9)");
#else
    Report("not available on this build");
#endif
}

#if defined(KYTY_HAS_FSR31)
namespace {
const vk::ImageSubresourceRange Range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

// SDK 1.1.3 checks physical-device dedicated-allocation support but calls
// the KHR spelling unconditionally. Vulkan 1.1+ provides the identical core
// command even when the promoted extension was not explicitly enabled.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL FrameGenDeviceProc(VkDevice device, const char* name) {
    const auto get = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
    if (!get || !name) return nullptr;
    auto proc = get(device, name);
    if (!proc && std::string_view(name) == "vkGetBufferMemoryRequirements2KHR") {
        proc = get(device, "vkGetBufferMemoryRequirements2");
    }
    if (!proc && std::string_view(name) == "vkGetImageMemoryRequirements2KHR") {
        proc = get(device, "vkGetImageMemoryRequirements2");
    }
    if (!proc && std::string_view(name) != "vkSetDebugUtilsObjectNameEXT" &&
        std::string_view(name) != "vkCmdBeginDebugUtilsLabelEXT" &&
        std::string_view(name) != "vkCmdEndDebugUtilsLabelEXT" &&
        std::string_view(name) != "vkCmdWriteBufferMarkerAMD" &&
        std::string_view(name) != "vkCmdWriteBufferMarker2AMD") {
        Report(fmt::format("SDK requested unavailable Vulkan command {}", name));
    }
    return proc;
}
#if defined(__APPLE__) && defined(KYTY_FFX_NATIVE_24)
bool CheckMacFrameGeneration(GraphicContext& gfx, bool& kosmickrisp) {
    vk::PhysicalDeviceSubgroupProperties subgroup {};
    vk::PhysicalDeviceDriverProperties driver {};
    driver.pNext = &subgroup;
    vk::PhysicalDeviceProperties2 properties {};
    properties.pNext = &driver;
    gfx.physical_device.getProperties2(&properties);
    std::string driver_name = driver.driverName.data();
    std::transform(driver_name.begin(), driver_name.end(), driver_name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    kosmickrisp = driver_name.find("kosmickrisp") != std::string::npos;
    Report(fmt::format("macOS driver {}; testing portable FP32/wave32 provider",
                       driver.driverName.data()));
    if (!gfx.storage_image_extended_formats_enabled ||
        !gfx.storage_image_read_without_format_enabled) {
        Report("required extended storage formats or formatless storage-image reads were not enabled");
        return false;
    }
    const auto operations = vk::SubgroupFeatureFlagBits::eBasic |
                            vk::SubgroupFeatureFlagBits::eVote |
                            vk::SubgroupFeatureFlagBits::eArithmetic |
                            vk::SubgroupFeatureFlagBits::eBallot |
                            vk::SubgroupFeatureFlagBits::eShuffle |
                            vk::SubgroupFeatureFlagBits::eShuffleRelative |
                            vk::SubgroupFeatureFlagBits::eQuad;
    if (!(subgroup.supportedStages & vk::ShaderStageFlagBits::eCompute) ||
        subgroup.subgroupSize != 32u || !subgroup.quadOperationsInAllStages ||
        (subgroup.supportedOperations & operations) != operations) {
        Report("compute wave32 subgroup operations required by the native provider are unavailable");
        return false;
    }
    const auto& limits = properties.properties.limits;
    if (limits.maxComputeWorkGroupInvocations < 256u || limits.maxComputeWorkGroupSize[0] < 256u) {
        Report("native provider requires at least 256 compute invocations per workgroup");
        return false;
    }
    // The pinned optical-flow and FI effects allocate these typed storage images.
    const vk::Format formats[] {
        vk::Format::eR8Uint, vk::Format::eR8Unorm, vk::Format::eR8G8Unorm,
        vk::Format::eR16G16Sint, vk::Format::eR16G16Sfloat, vk::Format::eR32Uint,
        vk::Format::eR32Sfloat, vk::Format::eR16G16B16A16Sfloat,
        vk::Format::eR16G16B16A16Unorm, vk::Format::eR8G8B8A8Unorm,
    };
    for (const auto format : formats) {
        const auto supported = gfx.GetFormatProperties(format).optimalTilingFeatures;
        auto required = vk::FormatFeatureFlagBits::eStorageImage |
                        vk::FormatFeatureFlagBits::eSampledImage;
        if (format == vk::Format::eR32Sfloat || format == vk::Format::eR16G16Sfloat) {
            required |= vk::FormatFeatureFlagBits::eColorAttachment;
        }
        if (format == vk::Format::eR32Uint) {
            required |= vk::FormatFeatureFlagBits::eStorageImageAtomic;
        }
        if ((supported & required) != required) {
            Report(fmt::format("required image-format capabilities unavailable for format {}",
                               static_cast<int>(format)));
            return false;
        }
    }
    return true;
}
#endif
void Transit(vk::CommandBuffer cmd, VulkanImage& image, vk::ImageLayout layout,
             vk::PipelineStageFlags2 stage, vk::AccessFlags2 access) {
    vk::ImageMemoryBarrier2 b {};
    b.srcStageMask = image.state.layout == vk::ImageLayout::eUndefined ?
                     vk::PipelineStageFlags2{} : image.state.pl_stage;
    b.srcAccessMask = image.state.layout == vk::ImageLayout::eUndefined ?
                      vk::AccessFlags2{} : image.state.access_mask;
    b.dstStageMask = stage; b.dstAccessMask = access;
    b.oldLayout = image.state.layout; b.newLayout = layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image.image; b.subresourceRange = Range;
    vk::DependencyInfo dep {};
    dep.imageMemoryBarrierCount = 1; dep.pImageMemoryBarriers = &b;
    cmd.pipelineBarrier2(dep);
    image.state = {stage, access, layout};
}
bool Allocate(GraphicContext& gfx, VulkanImage& image, vk::Extent2D size,
              vk::Format format, vk::ImageUsageFlags usage) {
    vk::ImageCreateInfo info {};
    info.imageType = vk::ImageType::e2D; info.format = format;
    info.extent = {size.width, size.height, 1};
    info.mipLevels = 1; info.arrayLayers = 1; info.samples = vk::SampleCountFlagBits::e1;
    info.tiling = vk::ImageTiling::eOptimal; info.usage = usage;
    info.sharingMode = vk::SharingMode::eExclusive;
    info.initialLayout = vk::ImageLayout::eUndefined;
    vk::ImageFormatProperties props {};
    if (gfx.GetImageFormatProperties(format, info.imageType, info.tiling, usage, {}, &props)
        != vk::Result::eSuccess || size.width > props.maxExtent.width ||
        size.height > props.maxExtent.height) return false;
    return gfx.CreateImage(info, image);
}
FfxApiResource Resource(const VulkanImage& image, bool write = false) {
    VkImageCreateInfo info {};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D; info.format = static_cast<VkFormat>(image.format);
    info.extent = {image.extent.width, image.extent.height, 1};
    info.mipLevels = 1; info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = static_cast<VkImageUsageFlags>(image.usage);
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    auto handle = static_cast<VkImage>(image.image);
    return ffxApiGetResourceVK(reinterpret_cast<void*>(handle),
        ffxApiGetImageResourceDescriptionVK(handle, info, write ? FFX_API_RESOURCE_USAGE_UAV : 0),
        write ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ);
}
}
#endif

struct Fsr31FrameGeneration::Impl {
    bool reset = true;
#if defined(KYTY_HAS_FSR31)
    SDL_SharedObject* module = nullptr;
    PfnFfxCreateContext create = nullptr;
    PfnFfxDestroyContext destroy = nullptr;
    PfnFfxQuery query = nullptr;
    PfnFfxConfigure configure = nullptr;
    PfnFfxDispatch dispatch = nullptr;
    ffxContext context = nullptr;
    GraphicContext* graphics = nullptr;
    VulkanImage color, depth, motion;
    vk::Extent2D extent {};
    uint64_t frame_id = 0;
    bool attempted = false, disabled = false, cleared = false;
    static constexpr float MaxHistoryGapMs = 150.0f;
    // Normal mode requires 25 native FPS. Explicit low-cadence testing permits
    // slower input, but never extrapolates through a stalled or loading frame.
    static float NativeBudgetMs() noexcept {
        return FrameGenerationLowCadence() ? 120.0f : 40.0f;
    }
    static constexpr uint32_t StableFrames = 8;
    uint32_t stable_frames = 0;
    std::chrono::steady_clock::time_point last {}, last_observed {};
    uint32_t cadence_samples = 0, cadence_skipped = 0;
    double cadence_total_ms = 0.0;
    float cadence_max_ms = 0.0f;
    ~Impl() {
        Release();
        if (module) SDL_UnloadObject(module);
    }
    void Release() {
        if (context) { destroy(&context, nullptr); context = nullptr; }
        if (graphics) for (auto* image : {&color, &depth, &motion})
            if (image->image) graphics->DeleteImage(*image);
        cleared = false; reset = true; frame_id = 0; last = {}; extent = vk::Extent2D{};
    }
    bool Load(GraphicContext& gfx) {
        if (attempted) return !disabled && module && create && destroy && query && configure && dispatch;
        attempted = true;
#if defined(__APPLE__) && defined(KYTY_FFX_NATIVE_24)
        bool kosmickrisp = false;
        if (!CheckMacFrameGeneration(gfx, kosmickrisp)) return false;
#endif
        std::filesystem::path path;
        if (const char* env = std::getenv("KYTY_FSR31_LIBRARY"); env && *env) {
            path = std::filesystem::u8path(env);
            if (!path.is_absolute()) return false;
        } else {
            const char* base = SDL_GetBasePath();
            if (!base) return false;
#if defined(_WIN32)
            path = std::filesystem::u8path(base) / "amd_fidelityfx_vk.dll";
#elif defined(__APPLE__)
#if defined(KYTY_FFX_NATIVE_24)
            const char* name = kosmickrisp
                ? "libamd_fidelityfx_framegeneration_kosmickrisp_vk.dylib"
                : "libamd_fidelityfx_framegeneration_vk.dylib";
#else
            const char* name = "libamd_fidelityfx_framegeneration_vk.dylib";
#endif
            path = std::filesystem::u8path(base) / name;
            std::error_code provider_error;
            if (!std::filesystem::exists(path, provider_error)) {
                path = std::filesystem::u8path(base) / "../Frameworks" / name;
            }
#else
            path = std::filesystem::u8path(base) / "libamd_fidelityfx_framegeneration_vk.so";
#endif
        }
        const auto utf8 = path.u8string();
        module = SDL_LoadObject(reinterpret_cast<const char*>(utf8.c_str()));
        if (!module) return false;
#if defined(__APPLE__) && defined(KYTY_FFX_NATIVE_24)
        // Match the implementation behind global physical-device queries as well as
        // FrameGenDeviceProc. A MoltenVK provider must never receive loader/ICD handles.
        using ProviderInstanceProc = PFN_vkGetInstanceProcAddr (*)();
        const auto provider_proc = reinterpret_cast<ProviderInstanceProc>(
            SDL_LoadFunction(module, "kytyFfxVulkanInstanceProcAddr"));
        const auto active_proc = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
        if (!provider_proc || !active_proc || provider_proc() != active_proc) {
            Report("provider Vulkan dispatch identity differs from the active renderer; rejected");
            SDL_UnloadObject(module);
            module = nullptr;
            return false;
        }
        Report(fmt::format("matched native provider {}", path.string()));
#endif
        create = reinterpret_cast<PfnFfxCreateContext>(SDL_LoadFunction(module, "ffxCreateContext"));
        destroy = reinterpret_cast<PfnFfxDestroyContext>(SDL_LoadFunction(module, "ffxDestroyContext"));
        query = reinterpret_cast<PfnFfxQuery>(SDL_LoadFunction(module, "ffxQuery"));
        configure = reinterpret_cast<PfnFfxConfigure>(SDL_LoadFunction(module, "ffxConfigure"));
        dispatch = reinterpret_cast<PfnFfxDispatch>(SDL_LoadFunction(module, "ffxDispatch"));
        if (!create || !destroy || !query || !configure || !dispatch) return false;
        uint64_t count = 0;
        ffxQueryDescGetVersions versions {};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
#if defined(KYTY_FFX_NATIVE_24)
        VkDeviceContext device_context {static_cast<VkDevice>(gfx.device),
                                        static_cast<VkPhysicalDevice>(gfx.physical_device),
                                        FrameGenDeviceProc};
        versions.device = &device_context;
#endif
        versions.outputCount = &count;
        return query(nullptr, &versions.header) == FFX_API_RETURN_OK && count != 0;
    }
    bool Ensure(GraphicContext& gfx, vk::Extent2D size, VulkanImage& output) {
        if (context && extent == size && output.image) return true;
        Release(); graphics = &gfx;
        if (output.image) gfx.DeleteImage(output);
        const auto input_usage = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled;
        const auto output_usage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled |
                                  vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
        if (!Allocate(gfx, color, size, vk::Format::eR8G8B8A8Unorm, input_usage) ||
            !Allocate(gfx, depth, size, vk::Format::eR32Sfloat, input_usage) ||
            !Allocate(gfx, motion, size, vk::Format::eR16G16Sfloat, input_usage) ||
            !Allocate(gfx, output, size, vk::Format::eR8G8B8A8Unorm, output_usage)) {
            Release(); if (output.image) gfx.DeleteImage(output); return false;
        }
        ffxCreateBackendVKDesc backend {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
#if defined(KYTY_FFX_NATIVE_24)
        backend.deviceContext = {static_cast<VkDevice>(gfx.device),
                                 static_cast<VkPhysicalDevice>(gfx.physical_device),
                                 FrameGenDeviceProc};
#else
        backend.vkDevice = static_cast<VkDevice>(gfx.device);
        backend.vkPhysicalDevice = static_cast<VkPhysicalDevice>(gfx.physical_device);
        backend.vkDeviceProcAddr = FrameGenDeviceProc;
#endif
        ffxCreateContextDescFrameGeneration desc {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        desc.header.pNext = &backend.header;
        desc.displaySize = {size.width, size.height};
        desc.maxRenderSize = desc.displaySize;
        desc.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
        if (!FrameGenDeviceProc(static_cast<VkDevice>(gfx.device), "vkGetBufferMemoryRequirements2KHR") ||
            !FrameGenDeviceProc(static_cast<VkDevice>(gfx.device), "vkGetImageMemoryRequirements2KHR")) {
            Release(); gfx.DeleteImage(output);
            Report("required Vulkan memory-requirements command unavailable");
            return false;
        }
        Report(fmt::format("creating optical-flow context {}x{}", size.width, size.height));
        gfx.LogMemoryBudget();
        const auto rc = create(&context, &desc.header, nullptr);
        if (rc != FFX_API_RETURN_OK || !context) {
            context = nullptr; Release(); gfx.DeleteImage(output);
            Report(fmt::format("context creation failed ({})", rc)); return false;
        }
        // The dense BDA table may add 512 MiB. Limit our retained additional
        // SDK and image allocations to 384 MiB, leaving room below 1 GiB.
        // Query after context creation, before recording any interpolation.
        FfxApiEffectMemoryUsage usage {};
        ffxQueryDescFrameGenerationGetGPUMemoryUsage memory {};
        memory.header.type = FFX_API_QUERY_DESC_TYPE_FRAMEGENERATION_GPU_MEMORY_USAGE;
        memory.gpuMemoryUsageFrameGeneration = &usage;
        const auto memory_rc = query(&context, &memory.header);
        constexpr uint64_t budget = 384ull * 1024 * 1024;
        uint64_t image_bytes = 0;
        for (const auto* image : {&color, &depth, &motion, &output}) {
            vk::MemoryRequirements requirements {};
            gfx.device.getImageMemoryRequirements(image->image, &requirements);
            if (requirements.size > budget - image_bytes) {
                image_bytes = budget + 1;
                break;
            }
            image_bytes += requirements.size;
        }
        if (memory_rc != FFX_API_RETURN_OK || usage.totalUsageInBytes == 0 ||
            image_bytes > budget || usage.totalUsageInBytes > budget - image_bytes) {
            Report(fmt::format("FG memory query result {}; SDK {} bytes, image requirements {} bytes; "
                               "cannot establish 384 MiB retained-resource limit, disabling FG",
                               memory_rc, usage.totalUsageInBytes, image_bytes));
            Release();
            gfx.DeleteImage(output);
            return false;
        }
        extent = size;
        Report(fmt::format("optical-flow context {}x{}; flat depth, zero motion; "
                           "SDK plus image requirements {:.1f} MiB",
                           size.width, size.height,
                           (usage.totalUsageInBytes + image_bytes) / (1024.0 * 1024.0)));
        return true;
    }
#endif
};
Fsr31FrameGeneration::Fsr31FrameGeneration(): m_impl(std::make_unique<Impl>()) {}
Fsr31FrameGeneration::~Fsr31FrameGeneration() = default;
void Fsr31FrameGeneration::Invalidate() noexcept {
    m_impl->reset = true;
#if defined(KYTY_HAS_FSR31)
    m_impl->last_observed = {}; m_impl->stable_frames = 0;
    m_impl->cadence_samples = 0;
    m_impl->cadence_skipped = 0;
    m_impl->cadence_total_ms = 0.0;
    m_impl->cadence_max_ms = 0.0f;
#endif
}
bool Fsr31FrameGeneration::ShouldProcessFrame() {
#if !defined(KYTY_HAS_FSR31)
    return false;
#else
    auto& s = *m_impl;
    if (!FrameGenerationRequested() || s.disabled) return false;
    const auto now = std::chrono::steady_clock::now();
    const auto previous = s.last_observed;
    s.last_observed = now;
    if (previous == std::chrono::steady_clock::time_point{}) return false;
    const float elapsed = std::chrono::duration<float, std::milli>(now - previous).count();
    const bool skip = elapsed > Impl::NativeBudgetMs();
    if (skip) s.stable_frames = 0;
    else if (s.stable_frames < Impl::StableFrames) ++s.stable_frames;
    ++s.cadence_samples;
    s.cadence_total_ms += elapsed;
    s.cadence_max_ms = std::max(s.cadence_max_ms, elapsed);
    if (skip) {
        // The previous implementation still ran Prepare and a reset
        // interpolation on every long frame, then discarded the output.
        // Leave the existing history untouched and re-prime once when
        // cadence recovers. Do not submit interpolation or wait for it.
        s.reset = true;
        if (++s.cadence_skipped == 1)
            Report(fmt::format("long native frame {:.1f} ms; deferring interpolation (history reset)", elapsed));
    }
    if (s.cadence_samples == 120) {
        Report(fmt::format("cadence: avg {:.1f} ms max {:.1f} ms; {} of {} intervals exceeded {:.0f} ms",
               s.cadence_total_ms / s.cadence_samples, s.cadence_max_ms,
               s.cadence_skipped, s.cadence_samples, Impl::NativeBudgetMs()));
        s.cadence_samples = 0;
        s.cadence_skipped = 0;
        s.cadence_total_ms = 0.0;
        s.cadence_max_ms = 0.0f;
    }
    return !skip && s.stable_frames >= Impl::StableFrames;
#endif
}
Fsr31FrameGeneration::Result Fsr31FrameGeneration::Generate(
    CommandBuffer& producer, VulkanImage& source, VulkanImage& output, vk::Extent2D target) {
#if !defined(KYTY_HAS_FSR31)
    (void)producer; (void)source; (void)output; (void)target;
    return Result::Unavailable;
#else
    auto& s = *m_impl;
    if (!FrameGenerationRequested() || s.disabled || !source.image ||
        source.samples != 1 || source.layers != 1 || source.mip_levels != 1 ||
        !source.subresource_states.empty() ||
        !(source.usage & vk::ImageUsageFlagBits::eTransferSrc) ||
        target.width < 64 || target.height < 64) {
        s.reset = true; return Result::Unavailable;
    }
    auto& gfx = producer.GetGraphics();
    const auto sf = gfx.GetFormatProperties(source.format).optimalTilingFeatures;
    const auto df = gfx.GetFormatProperties(vk::Format::eR8G8B8A8Unorm).optimalTilingFeatures;
    const auto required = vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eBlitSrc |
                          vk::FormatFeatureFlagBits::eStorageImage |
                          vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
    if (!(sf & vk::FormatFeatureFlagBits::eBlitSrc) || (df & required) != required) {
        s.reset = true; return Result::Unavailable;
    }
    if (!s.Load(gfx) || !s.Ensure(gfx, target, output)) {
        s.disabled = true; requested.store(false, std::memory_order_relaxed); Report("provider or resources unavailable; normal presentation retained");
        return Result::Unavailable;
    }
    const auto now = std::chrono::steady_clock::now();
    const float elapsed = s.frame_id ? std::chrono::duration<float, std::milli>(now - s.last).count() : 16.67f;
    const bool prime = s.reset || elapsed > Impl::MaxHistoryGapMs || s.frame_id == 0;
    s.last = now;
    const auto id = ++s.frame_id;
    const auto cmd = producer.Handle();
    ffxConfigureDescFrameGeneration config {};
    config.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    config.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    config.frameGenerationEnabled = true; config.frameID = id;
    config.generationRect = {0, 0, static_cast<int32_t>(target.width), static_cast<int32_t>(target.height)};
    if (s.configure(&s.context, &config.header) != FFX_API_RETURN_OK) {
        s.disabled = true; requested.store(false, std::memory_order_relaxed); Report("configuration rejected"); return Result::Unavailable;
    }
    Transit(cmd, source, vk::ImageLayout::eTransferSrcOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    Transit(cmd, s.color, vk::ImageLayout::eTransferDstOptimal,
            vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    if (source.format == s.color.format && source.extent.width == target.width &&
        source.extent.height == target.height && source.extent.depth == 1) {
        // No scaling or conversion is required. Use an exact transfer instead
        // of dispatching the driver's filtered blit implementation.
        vk::ImageCopy copy {};
        copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        copy.dstSubresource = copy.srcSubresource;
        copy.extent = {target.width, target.height, 1};
        cmd.copyImage(source.image, vk::ImageLayout::eTransferSrcOptimal,
                      s.color.image, vk::ImageLayout::eTransferDstOptimal, 1, &copy);
    } else {
        vk::ImageBlit blit {};
        blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
        blit.dstSubresource = blit.srcSubresource;
        blit.srcOffsets[1] = {static_cast<int32_t>(source.extent.width), static_cast<int32_t>(source.extent.height), 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(target.width), static_cast<int32_t>(target.height), 1};
        cmd.blitImage(source.image, vk::ImageLayout::eTransferSrcOptimal,
                      s.color.image, vk::ImageLayout::eTransferDstOptimal, 1, &blit,
                      (sf & vk::FormatFeatureFlagBits::eSampledImageFilterLinear) ? vk::Filter::eLinear : vk::Filter::eNearest);
    }
    Transit(cmd, s.color, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
    // Frank-style optical flow: the game has not supplied temporal data.
    if (!s.cleared) {
        for (auto* image : {&s.depth, &s.motion}) {
            Transit(cmd, *image, vk::ImageLayout::eTransferDstOptimal,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
            vk::ClearColorValue value {}; value.float32[0] = image == &s.depth ? 0.5f : 0.0f;
            cmd.clearColorImage(image->image, vk::ImageLayout::eTransferDstOptimal, &value, 1, &Range);
            Transit(cmd, *image, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderRead);
        }
        s.cleared = true;
    }
    Transit(cmd, output, vk::ImageLayout::eGeneral,
            vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite);
    ffxDispatchDescFrameGenerationPrepare prep {};
    prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE;
    prep.frameID = id;
    prep.commandList = reinterpret_cast<void*>(static_cast<VkCommandBuffer>(cmd));
    prep.renderSize = {target.width, target.height};
    prep.motionVectorScale = {1.0f, 1.0f};
    prep.frameTimeDelta = std::clamp(elapsed, 1.0f, Impl::MaxHistoryGapMs);
    prep.cameraNear = 0.1f; prep.cameraFar = 1000.0f;
    prep.cameraFovAngleVertical = 1.04719755f; prep.viewSpaceToMetersFactor = 1.0f;
    prep.depth = Resource(s.depth); prep.motionVectors = Resource(s.motion);
    auto rc = s.dispatch(&s.context, &prep.header);
    if (rc == FFX_API_RETURN_OK) {
        vk::MemoryBarrier2 memory {};
        memory.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
        memory.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
        memory.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
        memory.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
        vk::DependencyInfo dep {}; dep.memoryBarrierCount = 1; dep.pMemoryBarriers = &memory;
        cmd.pipelineBarrier2(dep);
        ffxDispatchDescFrameGeneration gen {};
        gen.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
        gen.commandList = prep.commandList;
        gen.presentColor = Resource(s.color); gen.outputs[0] = Resource(output, true);
        gen.numGeneratedFrames = 1; gen.reset = prime;
        gen.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        gen.minMaxLuminance[0] = 0.0f; gen.minMaxLuminance[1] = 100.0f;
        gen.generationRect = config.generationRect; gen.frameID = id;
        rc = s.dispatch(&s.context, &gen.header);
    }
    // The next presenter BeginCommand invalidates dynamic state.
    if (rc != FFX_API_RETURN_OK) {
        s.disabled = true; s.reset = true; requested.store(false, std::memory_order_relaxed);
        Report(fmt::format("dispatch failed ({}); ordinary presentation retained", rc));
        return Result::Failed;
    }
    s.reset = false;
    return prime ? Result::Primed : Result::Generated;
#endif
}
}