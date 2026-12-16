#include "common/assert.h"
#include "common/cpuPlacement.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/hangWatchdog.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/textureSparseResidency.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_format.h"
#include "graphics/host_gpu/aftermath.h"
#include "graphics/host_gpu/gpuBreadcrumbs.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/renderer/cache/uploadDma.h"
#include "graphics/host_gpu/renderer/commandRecorder.h"
#include "graphics/host_gpu/renderer/drawPrep/drawRun.h"
#include "graphics/host_gpu/renderer/eopTimestamps.h"
#include "graphics/host_gpu/renderer/gpuOpProfiler.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineFeedback.h"
#include "graphics/host_gpu/renderer/gpuTiming.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineFastFirst.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineLibrary.h"
#include "graphics/host_gpu/renderer/dlss.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/spirvLocalArrays.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/presentation/window/f32FlushSelfTest.h"
#include "graphics/presentation/window/windowInternal.h"
#include "graphics/shader/recompiler/CodegenOptions.h"
#include "graphics/shader/recompiler/ir/BindlessBindings.h"
#include "graphics/shader/recompiler/ir/passes/ResourceMaterialization.h"
#include "graphics/shader/recompiler/backend/spirv/SpirvEmitter.h"
#include "kernel/memory.h"
#include "libs/controller.h"
#include "loader/systemContent.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <unordered_map>
#include <mutex>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <vulkan/vk_platform.h>

// IWYU pragma: no_include <intrin.h>

#define KYTY_ENABLE_DEBUG_PRINTF

namespace Libs::Graphics {

struct VulkanExtensions {
	bool enable_validation_layers = false;

	std::vector<const char*>             required_extensions;
	std::vector<vk::ExtensionProperties> available_extensions;
	std::vector<const char*>             required_layers;
	std::vector<vk::LayerProperties>     available_layers;
};

vk::PhysicalDeviceVulkan11Features WindowContext::RequiredVulkan11Features() noexcept {
	vk::PhysicalDeviceVulkan11Features features {};
	features.storageBuffer16BitAccess = VK_TRUE;
	features.shaderDrawParameters     = VK_TRUE;
	return features;
}

vk::PhysicalDeviceVulkan12Features WindowContext::RequiredVulkan12Features() noexcept {
	vk::PhysicalDeviceVulkan12Features features {};
	features.samplerMirrorClampToEdge  = VK_TRUE;
	features.timelineSemaphore         = VK_TRUE;
	features.shaderOutputLayer         = VK_TRUE;
	features.shaderOutputViewportIndex = VK_TRUE;
	features.bufferDeviceAddress       = VK_TRUE;
#if !defined(__APPLE__)
	features.shaderBufferInt64Atomics  = VK_TRUE;
#endif
	features.storageBuffer8BitAccess   = VK_TRUE;
	features.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
	// shaderStorageBufferArrayNonUniformIndexing (required upstream since fd66f580b) is enabled
	// when supported (GraphicContext::storage_buffer_array_non_uniform_indexing_enabled) instead
	// of being required.
	return features;
}

vk::PhysicalDeviceVulkan13Features WindowContext::RequiredVulkan13Features() noexcept {
	vk::PhysicalDeviceVulkan13Features features {};
	features.dynamicRendering = VK_TRUE;
	features.synchronization2 = VK_TRUE;
	return features;
}

static bool HasExtension(const std::vector<vk::ExtensionProperties>& extensions, const char* name) {
	return std::any_of(extensions.begin(), extensions.end(),
	                   [name](const auto& ext) { return strcmp(ext.extensionName, name) == 0; });
}

static bool HasExtension(const std::vector<const char*>& extensions, const char* name) {
	return std::any_of(extensions.begin(), extensions.end(),
	                   [name](const char* ext) { return strcmp(ext, name) == 0; });
}

static bool HasLayer(const std::vector<vk::LayerProperties>& layers, const char* name) {
	return std::any_of(layers.begin(), layers.end(),
	                   [name](const auto& layer) { return strcmp(layer.layerName, name) == 0; });
}

static void GetSurfaceCapabilities(vk::PhysicalDevice physical_device, vk::SurfaceKHR surface,
                                   SurfaceCapabilities& r) {
	RequireVulkanSuccess(physical_device.getSurfaceCapabilitiesKHR(surface, &r.capabilities),
	                     "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");

	r.formats = EnumerateVulkan<vk::SurfaceFormatKHR>( // @suppress("Ambiguous problem")
	    "vkGetPhysicalDeviceSurfaceFormatsKHR", [&](uint32_t* count, vk::SurfaceFormatKHR* values) {
		    return physical_device.getSurfaceFormatsKHR(surface, count, values);
	    });
	EXIT_NOT_IMPLEMENTED(r.formats.empty());

	r.present_modes = EnumerateVulkan<vk::PresentModeKHR>( // @suppress("Ambiguous problem")
	    "vkGetPhysicalDeviceSurfacePresentModesKHR",
	    [&](uint32_t* count, vk::PresentModeKHR* values) {
		    return physical_device.getSurfacePresentModesKHR(surface, count, values);
	    });
	EXIT_NOT_IMPLEMENTED(r.present_modes.empty());
}

static bool CheckFormat(vk::PhysicalDevice device, vk::Format format, bool tile,
                        vk::FormatFeatureFlags features) {
	vk::FormatProperties format_props {};
	device.getFormatProperties(format, &format_props);

	const auto supported_features =
	    (tile ? format_props.optimalTilingFeatures : format_props.linearTilingFeatures);
	return (supported_features & features) == features;
}

static uint32_t VulkanFindQueueFamily(vk::PhysicalDevice device, vk::SurfaceKHR surface) {
	EXIT_IF(device == nullptr);
	EXIT_IF(surface == nullptr);

	uint32_t queue_family_count = 0;
	device.getQueueFamilyProperties(&queue_family_count, nullptr);
	std::vector<vk::QueueFamilyProperties> queue_families(queue_family_count);
	device.getQueueFamilyProperties(&queue_family_count, queue_families.data());

	const auto required = vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute;
	for (uint32_t family = 0; family < queue_family_count; family++) {
		const auto& properties             = queue_families[family];
		vk::Bool32  presentation_supported = VK_FALSE;
		RequireVulkanSuccess(device.getSurfaceSupportKHR(family, surface, &presentation_supported),
		                     "vkGetPhysicalDeviceSurfaceSupportKHR");

		LOGF("\tqueue family: %s [count = %u], [present = %s]\n",
		     vk::to_string(properties.queueFlags).c_str(), properties.queueCount,
		     (presentation_supported == VK_TRUE ? "true" : "false"));
		if (properties.queueCount != 0 && (properties.queueFlags & required) == required &&
		    presentation_supported == VK_TRUE) {
			LOGF("\tselected universal queue family %u\n", family);
			return family;
		}
	}
	return static_cast<uint32_t>(-1);
}

// On failure out_device is null and out_rejections says why each device was skipped.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static void VulkanFindPhysicalDevice(vk::Instance instance, vk::SurfaceKHR surface,
                                     const std::vector<const char*>& device_extensions,
                                     SurfaceCapabilities&            out_capabilities,
                                     vk::PhysicalDevice& out_device, uint32_t& out_queue_family,
                                     std::string& out_rejections) {
	EXIT_IF(instance == nullptr);
	EXIT_IF(surface == nullptr);

	auto devices = EnumerateVulkan<vk::PhysicalDevice>(
	    "vkEnumeratePhysicalDevices", [&](uint32_t* count, vk::PhysicalDevice* values) {
		    return instance.enumeratePhysicalDevices(count, values);
	    });
	EXIT_NOT_IMPLEMENTED(devices.empty());

	if (Config::GetGpuIndex() >= 0) {
		if (static_cast<size_t>(Config::GetGpuIndex()) < devices.size()) {
			devices = {devices[Config::GetGpuIndex()]};
		} else {
			LOGF("Vulkan GPU index %d is unavailable; selecting automatically\n",
			     Config::GetGpuIndex());
		}
	} else if (vk::PhysicalDevice headset; Vr::OpenXrPhysicalDevice(instance, headset)) {
		devices = {headset}; // The headset runtime renders on this GPU.
	}

	vk::PhysicalDevice  best_device       = nullptr;
	uint32_t            best_queue_family = static_cast<uint32_t>(-1);
	SurfaceCapabilities best_capabilities;
	std::tuple<int, int, uint64_t> best_rank {};
	std::string                    best_name;

	for (const auto& device: devices) {
		bool skip_device = false;

		vk::PhysicalDeviceProperties device_properties {};
		device.getProperties(&device_properties);

		const auto reject = [&](const std::string& reason) {
			LOGF("%s\n", reason.c_str());
			out_rejections +=
			    skip_device ? "; " : fmt::format("\n  {}: ", device_properties.deviceName.data());
			out_rejections += reason;
			skip_device = true;
		};

		LOGF("Vulkan device: %s\n", device_properties.deviceName.data());
		if (device_properties.apiVersion < VULKAN_TARGET_API_VERSION) {
			reject(fmt::format("Vulkan {}.{} is required, but device supports only {}.{}.{}",
			                   VK_VERSION_MAJOR(VULKAN_TARGET_API_VERSION),
			                   VK_VERSION_MINOR(VULKAN_TARGET_API_VERSION),
			                   VK_VERSION_MAJOR(device_properties.apiVersion),
			                   VK_VERSION_MINOR(device_properties.apiVersion),
			                   VK_VERSION_PATCH(device_properties.apiVersion)));
			continue;
		}

		vk::PhysicalDeviceFeatures2 device_features2 {};

		vk::PhysicalDeviceVulkan13Features features13 {};

		vk::PhysicalDeviceColorWriteEnableFeaturesEXT color_write_ext {};
		vk::PhysicalDeviceImageViewMinLodFeaturesEXT  image_view_min_lod {};
		color_write_ext.pNext = &image_view_min_lod;

		vk::PhysicalDeviceDepthClipEnableFeaturesEXT depth_clip_enable {};
		depth_clip_enable.pNext = &color_write_ext;

		vk::PhysicalDeviceDepthClipControlFeaturesEXT depth_clip_control {};
		depth_clip_control.pNext = &depth_clip_enable;

		vk::PhysicalDeviceVulkan12Features features12 {};
		vk::PhysicalDeviceVulkan11Features features11 {};
#if defined(__APPLE__)
		features12.pNext = &depth_clip_control;
#else
		vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR fragment_barycentric {};
		fragment_barycentric.pNext = &depth_clip_control;
		features12.pNext           = &fragment_barycentric;
#endif
		features11.pNext       = features12.pNext;
		features12.pNext       = &features11;
		features13.pNext       = &features12;
		device_features2.pNext = &features13;

		device.getFeatures2(&device_features2);
		const auto required_features12 = WindowContext::RequiredVulkan12Features();
		const auto required_features13 = WindowContext::RequiredVulkan13Features();

		const auto queue_family = VulkanFindQueueFamily(device, surface);
		if (queue_family == static_cast<uint32_t>(-1)) {
			reject("No universal graphics, compute, and presentation queue");
		}

		const auto check_feature = [&](vk::Bool32 supported, const char* name,
		                               vk::Bool32 required = VK_TRUE) {
			if (required == VK_TRUE && supported != VK_TRUE) {
				reject(fmt::format("{} is not supported", name));
			}
		};

		// Optional (VulkanCreateDevice): without them the renderer keeps static colour-write masks
		// and lets depth clamping stand in for the depth-clip switch, as on MoltenVK.
		if (color_write_ext.colorWriteEnable != VK_TRUE) {
			LOGF("colorWriteEnable is not supported\n");
		}
#if !defined(__APPLE__)
		check_feature(image_view_min_lod.minLod, "image view minLod");
#endif

		check_feature(depth_clip_control.depthClipControl, "depthClipControl");
		if (depth_clip_enable.depthClipEnable != VK_TRUE) {
			LOGF("depthClipEnable is not supported\n");
		}
#if !defined(__APPLE__)
		check_feature(device_features2.features.depthClamp, "depthClamp");
		// Optional (upstream 890393fbe): only pixel shaders with per-vertex/barycentric inputs need it.
		if (fragment_barycentric.fragmentShaderBarycentric != VK_TRUE) {
			LOGF("fragmentShaderBarycentric is not supported\n");
		}
#endif

		check_feature(features12.samplerMirrorClampToEdge, "samplerMirrorClampToEdge",
		              required_features12.samplerMirrorClampToEdge);
		check_feature(features11.storageBuffer16BitAccess, "storageBuffer16BitAccess",
		              WindowContext::RequiredVulkan11Features().storageBuffer16BitAccess);
		check_feature(features11.shaderDrawParameters, "shaderDrawParameters",
		              WindowContext::RequiredVulkan11Features().shaderDrawParameters);
		check_feature(features12.storageBuffer8BitAccess, "storageBuffer8BitAccess",
		              required_features12.storageBuffer8BitAccess);
		check_feature(features12.timelineSemaphore, "timelineSemaphore",
		              required_features12.timelineSemaphore);
		check_feature(features12.shaderOutputLayer, "shaderOutputLayer",
		              required_features12.shaderOutputLayer);
		check_feature(features12.shaderOutputViewportIndex, "shaderOutputViewportIndex",
		              required_features12.shaderOutputViewportIndex);
		check_feature(features12.bufferDeviceAddress, "bufferDeviceAddress",
		              required_features12.bufferDeviceAddress);
		check_feature(features12.shaderBufferInt64Atomics, "shaderBufferInt64Atomics",
		              required_features12.shaderBufferInt64Atomics);
		check_feature(features12.shaderSampledImageArrayNonUniformIndexing,
		              "shaderSampledImageArrayNonUniformIndexing",
		              required_features12.shaderSampledImageArrayNonUniformIndexing);
		check_feature(features13.robustImageAccess, "robustImageAccess");
		check_feature(features13.dynamicRendering, "dynamicRendering",
		              required_features13.dynamicRendering);
		check_feature(features13.synchronization2, "synchronization2",
		              required_features13.synchronization2);
		check_feature(device_features2.features.sampleRateShading, "sampleRateShading");
		check_feature(device_features2.features.depthBiasClamp, "depthBiasClamp");
		check_feature(device_features2.features.shaderClipDistance, "shaderClipDistance");
#if !defined(__APPLE__)
		check_feature(device_features2.features.shaderCullDistance, "shaderCullDistance");
#endif
		check_feature(device_features2.features.largePoints, "largePoints");
		check_feature(device_features2.features.multiViewport, "multiViewport");
#if defined(__APPLE__)
		if (device_features2.features.fillModeNonSolid != VK_TRUE) {
			LOGF("fillModeNonSolid is not supported: non-solid polygons use filled rendering\n");
		}
#else
		check_feature(device_features2.features.fillModeNonSolid, "fillModeNonSolid");
#endif
		check_feature(device_features2.features.fragmentStoresAndAtomics,
		              "fragmentStoresAndAtomics");
		// Device creation requires these too (EXIT_NOT_IMPLEMENTED there): a device without them is
		// skipped here instead of chosen and then exited on. Based on Senaxx/KytyPS5 7ef27c254.
		check_feature(device_features2.features.shaderInt64, "shaderInt64");
		check_feature(device_features2.features.vertexPipelineStoresAndAtomics,
		              "vertexPipelineStoresAndAtomics");
		check_feature(device_features2.features.dualSrcBlend, "dualSrcBlend");

		check_feature(device_features2.features.samplerAnisotropy, "samplerAnisotropy");
		check_feature(device_features2.features.robustBufferAccess, "robustBufferAccess");
#if defined(__APPLE__)
		if (device_features2.features.depthBounds != VK_TRUE) {
			LOGF("depthBounds is not supported\n");
		}
#else
		check_feature(device_features2.features.depthBounds, "depthBounds");
#endif
		check_feature(device_features2.features.shaderStorageImageWriteWithoutFormat,
		              "shaderStorageImageWriteWithoutFormat");

		check_feature(device_features2.features.shaderImageGatherExtended,
		              "shaderImageGatherExtended");

		check_feature(device_features2.features.independentBlend, "independentBlend");
		check_feature(device_features2.features.tessellationShader, "tessellationShader");

		if (!skip_device) {
			auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
			    "vkEnumerateDeviceExtensionProperties",
			    [&](uint32_t* count, vk::ExtensionProperties* values) {
				    return device.enumerateDeviceExtensionProperties(nullptr, count, values);
			    });
			EXIT_NOT_IMPLEMENTED(available_extensions.empty());

			for (const char* ext: device_extensions) {
				if (!HasExtension(available_extensions, ext)) {
					reject(fmt::format("{} is not supported", ext));
				}
			}

			if (skip_device) {
				for (const auto& ext: available_extensions) {
					LOGF("Vulkan available extension: %s, version = %u\n", ext.extensionName.data(),
					     ext.specVersion);
				}
			}
		}

		SurfaceCapabilities candidate_capabilities;
		if (!skip_device) {
			GetSurfaceCapabilities(device, surface, candidate_capabilities);

			if (!(candidate_capabilities.capabilities.supportedUsageFlags &
			      vk::ImageUsageFlagBits::eTransferDst)) {
				reject("Surface cannot be destination of blit");
			}
		}

		const auto check_format = [&](vk::Format format, vk::FormatFeatureFlags features,
		                              const char* usage) {
			if (!skip_device && !CheckFormat(device, format, true, features)) {
				reject(fmt::format("Format vk::Format::e{} cannot be used as {}",
				                   vk::to_string(format), usage));
			}
		};

		const auto depth_features = vk::FormatFeatureFlagBits::eDepthStencilAttachment;
		const auto texture_features =
		    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferDst;
		const auto storage_features =
		    vk::FormatFeatureFlagBits::eStorageImage | vk::FormatFeatureFlagBits::eTransferDst;

		check_format(vk::Format::eD32Sfloat, depth_features, "depth buffer");
		check_format(vk::Format::eD32SfloatS8Uint, depth_features, "depth buffer");
		check_format(vk::Format::eD16Unorm, depth_features, "depth buffer");
		check_format(vk::Format::eBc3SrgbBlock, texture_features, "texture");
		check_format(vk::Format::eR8G8B8A8Srgb, texture_features, "texture");
		check_format(vk::Format::eR8Unorm, texture_features, "texture");
		check_format(vk::Format::eR8G8Unorm, texture_features, "texture");

		if (!skip_device &&
		    !CheckFormat(device, vk::Format::eR8G8B8A8Srgb, true, storage_features)) {
			LOGF("Format vk::Format::eR8G8B8A8Srgb cannot be used as storage image\n");
			check_format(vk::Format::eR8G8B8A8Unorm, storage_features, "storage image");
		}

		if (!skip_device &&
		    !CheckFormat(device, vk::Format::eB8G8R8A8Srgb, true, storage_features)) {
			LOGF("Format vk::Format::eB8G8R8A8Srgb cannot be used as storage image\n");
			check_format(vk::Format::eB8G8R8A8Unorm, storage_features, "storage image");
		}

		if (!skip_device && device_properties.limits.maxSamplerAnisotropy < 16.0f) {
			reject("maxSamplerAnisotropy < 16.0f");
		}

		if (skip_device) {
			continue;
		}

		// Automatic choice: a discrete GPU over an integrated one (a Ryzen iGPU next to an RTX card),
		// a native driver over a layered one (Microsoft's D3D12-based "Dozen" driver can list the same
		// card again as a discrete GPU), then the most device-local memory; the first wins a tie.
		vk::PhysicalDeviceDriverProperties driver_properties {};
		vk::PhysicalDeviceProperties2      properties2 {};
		properties2.pNext = &driver_properties;
		device.getProperties2(&properties2);
		const auto memory_properties = device.getMemoryProperties();
		uint64_t   local_bytes       = 0;
		for (uint32_t i = 0; i < memory_properties.memoryHeapCount; i++) {
			if (memory_properties.memoryHeaps[i].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
				local_bytes = std::max<uint64_t>(local_bytes, memory_properties.memoryHeaps[i].size);
			}
		}
		const bool layered = driver_properties.driverID == vk::DriverId::eMesaDozen;
		const int  type_rank =
		    device_properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu     ? 3
		    : device_properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu ? 2
		    : device_properties.deviceType == vk::PhysicalDeviceType::eVirtualGpu    ? 1
		                                                                             : 0;
		const auto rank = std::make_tuple(layered ? 0 : 1, type_rank, local_bytes);
		LOGF("Vulkan device candidate: %s (type %d, driver %d, %.1f GiB device-local)\n",
		     device_properties.deviceName.data(), type_rank, static_cast<int>(driver_properties.driverID),
		     static_cast<double>(local_bytes) / (1024.0 * 1024.0 * 1024.0));
		if (best_device == nullptr || rank > best_rank) {
			best_device       = device;
			best_queue_family = queue_family;
			best_capabilities = std::move(candidate_capabilities);
			best_rank         = rank;
			best_name         = device_properties.deviceName.data();
		}
	}

	if (best_device != nullptr) {
		std::printf("Kyty GPU: %s (%s)\n", best_name.c_str(),
		            Config::GetGpuIndex() >= 0 ? "selected in the launcher" : "automatic choice");
	}
	out_device       = best_device;
	out_queue_family = best_queue_family;
	if (best_device != nullptr) {
		out_capabilities = std::move(best_capabilities);
	}
}

// Guest shaders flush f32 denormals and keep f16/f64 ones (FLOAT_MODE 0xC0). Tell the SPIR-V
// emitter which float-control execution modes this device accepts. With independence NONE all
// widths must share one mode, so nothing is declared there. KYTY_SHADER_FLOAT_CONTROLS=0
// keeps the host defaults.
static void ConfigureShaderFloatControls(const vk::PhysicalDeviceVulkan12Properties& properties) {
	namespace Spirv = ShaderRecompiler::Spirv;
	Spirv::HostFloatControls controls {};
	const auto*              env     = std::getenv("KYTY_SHADER_FLOAT_CONTROLS");
	const bool               enabled = env == nullptr || std::strcmp(env, "0") != 0;
	const auto independence          = properties.denormBehaviorIndependence;
	if (enabled && independence != vk::ShaderFloatControlsIndependence::eNone) {
		controls.denorm_flush_f32 = properties.shaderDenormFlushToZeroFloat32 == VK_TRUE;
		const bool preserve16     = properties.shaderDenormPreserveFloat16 == VK_TRUE;
		const bool preserve64     = properties.shaderDenormPreserveFloat64 == VK_TRUE;
		if (independence == vk::ShaderFloatControlsIndependence::eAll) {
			controls.denorm_preserve_f16 = preserve16;
			controls.denorm_preserve_f64 = preserve64;
		} else {
			// 32_BIT_ONLY: 16- and 64-bit types must share a mode.
			controls.denorm_preserve_f16 = preserve16 && preserve64;
			controls.denorm_preserve_f64 = preserve16 && preserve64;
		}
	}
	Spirv::SetHostFloatControls(controls);
	LOGF("Vulkan float controls: independence=%s ftz32=%s preserve16=%s preserve64=%s%s\n",
	     vk::to_string(independence).c_str(), controls.denorm_flush_f32 ? "true" : "false",
	     controls.denorm_preserve_f16 ? "true" : "false",
	     controls.denorm_preserve_f64 ? "true" : "false", enabled ? "" : " (disabled by env)");
}

static std::string FormatBytes(uint64_t bytes) {
	if (bytes >= (1ull << 30u)) {
		return fmt::format("{:.1f} GiB", static_cast<double>(bytes) / static_cast<double>(1ull << 30u));
	}
	return fmt::format("{} MiB", bytes >> 20u);
}

// "Kyty GPU capabilities:" lines on the console, so a player's log answers device questions
// (driver, architecture, memory, mesh limits, float controls, subgroups, features) without tests.
// Also resolves KYTY_VS_OUTPUT_GUARD / KYTY_MESH_OUTPUT_GUARD (auto: on for NVIDIA Turing only).
static void PrintGpuCapabilities(GraphicContext& graphics, const vk::PhysicalDeviceProperties& props,
                                 const vk::PhysicalDeviceVulkan11Properties&            p11,
                                 const vk::PhysicalDeviceVulkan12Properties&            p12,
                                 const vk::PhysicalDeviceSubgroupSizeControlProperties& subgroup,
                                 const vk::PhysicalDeviceFeatures&                      f10,
                                 const vk::PhysicalDeviceVulkan12Features&              f12,
                                 const vk::PhysicalDeviceVulkan13Features&              f13,
                                 const vk::PhysicalDeviceRobustness2FeaturesEXT*        robustness2,
                                 bool workgroup_explicit_layout) {
	namespace Compat        = DeviceCompat;
	const auto architecture = Compat::GuessNvidiaArchitecture(props.vendorID, props.deviceID);
	const auto driver       = props.driverVersion;
	const std::string driver_text =
	    props.vendorID == Compat::NvidiaVendorId
	        ? fmt::format("NVIDIA {}.{:02}", (driver >> 22u) & 0x3ffu, (driver >> 14u) & 0xffu)
	        : fmt::format("{}.{}.{} (0x{:08x})", VK_VERSION_MAJOR(driver), VK_VERSION_MINOR(driver),
	                      VK_VERSION_PATCH(driver), driver);
	std::printf("Kyty GPU capabilities: %s, vendor 0x%04x device 0x%04x = %s; driver %s (%s %s); "
	            "Vulkan %u.%u.%u\n",
	            props.deviceName.data(), props.vendorID, props.deviceID,
	            Compat::NvidiaArchitectureName(architecture), driver_text.c_str(),
	            p12.driverName.data(), p12.driverInfo.data(), VK_VERSION_MAJOR(props.apiVersion),
	            VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

	// Memory: VRAM, the host-visible part of it (Resizable BAR), and the driver budget.
	const auto& memory = graphics.physical_device_memory_properties;
	uint64_t    vram   = 0;
	uint64_t    bar    = 0;
	uint64_t    host   = 0;
	uint32_t    vram_heap = 0;
	for (uint32_t heap = 0; heap < memory.memoryHeapCount; heap++) {
		const auto size = memory.memoryHeaps[heap].size;
		if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
			if (size > vram) {
				vram      = size;
				vram_heap = heap;
			}
		} else {
			host = std::max(host, size);
		}
	}
	for (uint32_t type = 0; type < memory.memoryTypeCount; type++) {
		const auto flags = memory.memoryTypes[type].propertyFlags;
		if ((flags & vk::MemoryPropertyFlagBits::eDeviceLocal) &&
		    (flags & vk::MemoryPropertyFlagBits::eHostVisible)) {
			bar = std::max(bar, memory.memoryHeaps[memory.memoryTypes[type].heapIndex].size);
		}
	}
	std::string budget = "no VK_EXT_memory_budget";
	if (graphics.memory_budget_ext_enabled) {
		vk::PhysicalDeviceMemoryBudgetPropertiesEXT budget_props {};
		vk::PhysicalDeviceMemoryProperties2         memory2 {};
		memory2.pNext = &budget_props;
		graphics.physical_device.getMemoryProperties2(&memory2);
		budget = fmt::format("budget {} (used by this process {})",
		                     FormatBytes(budget_props.heapBudget[vram_heap]),
		                     FormatBytes(budget_props.heapUsage[vram_heap]));
	}
	std::printf("Kyty GPU capabilities: VRAM %s, %s; device-local host-visible heap %s (Resizable "
	            "BAR %s); system heap %s\n",
	            FormatBytes(vram).c_str(), budget.c_str(), FormatBytes(bar).c_str(),
	            bar >= (2ull << 30u) ? "on" : "off", FormatBytes(host).c_str());

	if (graphics.mesh_shader_enabled) {
		const auto& m = graphics.mesh_shader_properties;
		std::printf("Kyty GPU capabilities: mesh shaders: invocations %u (preferred %u), group size "
		            "%u, output vertices %u primitives %u components %u, output memory %u, "
		            "payload+output %u, shared %u; granularity vertex %u primitive %u; prefers "
		            "local-invocation output vertex %u primitive %u, compact vertex %u primitive %u\n",
		            m.maxMeshWorkGroupInvocations, m.maxPreferredMeshWorkGroupInvocations,
		            m.maxMeshWorkGroupSize[0], m.maxMeshOutputVertices, m.maxMeshOutputPrimitives,
		            m.maxMeshOutputComponents, m.maxMeshOutputMemorySize,
		            m.maxMeshPayloadAndOutputMemorySize, m.maxMeshSharedMemorySize,
		            m.meshOutputPerVertexGranularity, m.meshOutputPerPrimitiveGranularity,
		            static_cast<uint32_t>(m.prefersLocalInvocationVertexOutput),
		            static_cast<uint32_t>(m.prefersLocalInvocationPrimitiveOutput),
		            static_cast<uint32_t>(m.prefersCompactVertexOutput),
		            static_cast<uint32_t>(m.prefersCompactPrimitiveOutput));
	} else {
		std::printf("Kyty GPU capabilities: mesh shaders: unavailable\n");
	}

	const auto independence = [](vk::ShaderFloatControlsIndependence value) {
		return value == vk::ShaderFloatControlsIndependence::eAll         ? "all"
		       : value == vk::ShaderFloatControlsIndependence::e32BitOnly ? "32-bit only"
		                                                                   : "none";
	};
	const auto bits3 = [](vk::Bool32 a, vk::Bool32 b, vk::Bool32 c) {
		return fmt::format("{}{}{}", a ? 1 : 0, b ? 1 : 0, c ? 1 : 0);
	};
	const auto declared = ShaderRecompiler::Spirv::GetHostFloatControls();
	std::printf("Kyty GPU capabilities: float controls (f16 f32 f64 bits): denorm independence %s, "
	            "rounding independence %s; denorm preserve %s, flush %s; RTE %s, RTZ %s; signed "
	            "zero/inf/nan %s; Kyty declares ftz32 %u preserve16 %u preserve64 %u\n",
	            independence(p12.denormBehaviorIndependence),
	            independence(p12.roundingModeIndependence),
	            bits3(p12.shaderDenormPreserveFloat16, p12.shaderDenormPreserveFloat32,
	                  p12.shaderDenormPreserveFloat64)
	                .c_str(),
	            bits3(p12.shaderDenormFlushToZeroFloat16, p12.shaderDenormFlushToZeroFloat32,
	                  p12.shaderDenormFlushToZeroFloat64)
	                .c_str(),
	            bits3(p12.shaderRoundingModeRTEFloat16, p12.shaderRoundingModeRTEFloat32,
	                  p12.shaderRoundingModeRTEFloat64)
	                .c_str(),
	            bits3(p12.shaderRoundingModeRTZFloat16, p12.shaderRoundingModeRTZFloat32,
	                  p12.shaderRoundingModeRTZFloat64)
	                .c_str(),
	            bits3(p12.shaderSignedZeroInfNanPreserveFloat16,
	                  p12.shaderSignedZeroInfNanPreserveFloat32,
	                  p12.shaderSignedZeroInfNanPreserveFloat64)
	                .c_str(),
	            declared.denorm_flush_f32 ? 1u : 0u, declared.denorm_preserve_f16 ? 1u : 0u,
	            declared.denorm_preserve_f64 ? 1u : 0u);

	std::printf("Kyty GPU capabilities: subgroups: size %u (min %u max %u), required-size stages "
	            "0x%x, size control %s; supported stages 0x%x operations 0x%x, quad ops in all "
	            "stages %u\n",
	            p11.subgroupSize, subgroup.minSubgroupSize, subgroup.maxSubgroupSize,
	            static_cast<vk::ShaderStageFlags::MaskType>(subgroup.requiredSubgroupSizeStages),
	            f13.subgroupSizeControl ? "yes" : "no",
	            static_cast<vk::ShaderStageFlags::MaskType>(p11.subgroupSupportedStages),
	            static_cast<vk::SubgroupFeatureFlags::MaskType>(p11.subgroupSupportedOperations),
	            static_cast<uint32_t>(p11.subgroupQuadOperationsInAllStages));

	std::printf("Kyty GPU capabilities: features: int16 %u int64 %u float64 %u float16 %u int8 %u "
	            "storage8 %u BDA %u memory model %u demote %u maintenance4 %u robustBufferAccess %u "
	            "robustBufferAccess2 %u robustImageAccess2 %u nullDescriptor %u workgroup layout %u "
	            "buffer int64 atomics %u\n",
	            static_cast<uint32_t>(f10.shaderInt16), static_cast<uint32_t>(f10.shaderInt64),
	            static_cast<uint32_t>(f10.shaderFloat64), static_cast<uint32_t>(f12.shaderFloat16),
	            static_cast<uint32_t>(f12.shaderInt8),
	            static_cast<uint32_t>(f12.storageBuffer8BitAccess),
	            static_cast<uint32_t>(f12.bufferDeviceAddress),
	            static_cast<uint32_t>(f12.vulkanMemoryModel),
	            static_cast<uint32_t>(f13.shaderDemoteToHelperInvocation),
	            static_cast<uint32_t>(f13.maintenance4), static_cast<uint32_t>(f10.robustBufferAccess),
	            robustness2 != nullptr ? static_cast<uint32_t>(robustness2->robustBufferAccess2) : 0u,
	            robustness2 != nullptr ? static_cast<uint32_t>(robustness2->robustImageAccess2) : 0u,
	            robustness2 != nullptr ? static_cast<uint32_t>(robustness2->nullDescriptor) : 0u,
	            workgroup_explicit_layout ? 1u : 0u,
	            static_cast<uint32_t>(f12.shaderBufferInt64Atomics));

	// Undefined geometry outputs (SpirvEmitter.h, HostGeometryGuard).
	const auto vertex_mode = Compat::ParseQuirkMode(std::getenv("KYTY_VS_OUTPUT_GUARD"));
	const auto mesh_mode   = Compat::ParseQuirkMode(std::getenv("KYTY_MESH_OUTPUT_GUARD"));
	const bool automatic   = Compat::GeometryOutputGuardAutomatic(architecture);
	const ShaderRecompiler::Spirv::HostGeometryGuard guard {
	    .vertex_outputs = Compat::ResolveQuirk(vertex_mode, automatic),
	    .mesh_outputs   = Compat::ResolveQuirk(mesh_mode, automatic),
	};
	ShaderRecompiler::Spirv::SetHostGeometryGuard(guard);
	std::printf("Kyty GPU capabilities: geometry output guard: vertex %s (KYTY_VS_OUTPUT_GUARD=%s), "
	            "mesh %s (KYTY_MESH_OUTPUT_GUARD=%s); auto is %s on this GPU\n",
	            guard.vertex_outputs ? "on" : "off", Compat::QuirkModeName(vertex_mode),
	            guard.mesh_outputs ? "on" : "off", Compat::QuirkModeName(mesh_mode),
	            automatic ? "on (NVIDIA Turing)" : "off");
}

static vk::Device VulkanCreateDevice(GraphicContext& graphics,
	                                 std::vector<const char*>& device_extensions, size_t base_extension_count) {
	const auto physical_device = graphics.physical_device;
	const auto queue_family    = graphics.queue_family;
	EXIT_IF(physical_device == nullptr);
	EXIT_IF(queue_family == static_cast<uint32_t>(-1));

	// Queue 0 carries every scheduler submission and presentation. A second queue of the same
	// family (KYTY_SIDE_QUEUE, default on when the family has one) runs side-copy readbacks, so a
	// copy waits only for its producer instead of for everything queued ahead of it on queue 0.
	// Buffers stay EXCLUSIVE: ownership is per family, and both queues share it.
	uint32_t family_queue_count = 0;
	{
		uint32_t count = 0;
		physical_device.getQueueFamilyProperties(&count, nullptr);
		std::vector<vk::QueueFamilyProperties> families(count);
		physical_device.getQueueFamilyProperties(&count, families.data());
		if (queue_family < count) {
			family_queue_count = families[queue_family].queueCount;
		}
	}
	// Under --rd the side queue defaults off: with it, a RenderDoc session lost the device in the
	// Yotei menu after 65 s; with KYTY_SIDE_QUEUE=0 it ran clean (Phase A rd1/rd2).
	// KYTY_SIDE_QUEUE=1 still turns it on.
	const bool side_queue_requested = [] {
		const auto* value = std::getenv("KYTY_SIDE_QUEUE");
		if (value == nullptr) {
			return !Config::RenderDocEnabled();
		}
		return std::strcmp(value, "0") != 0;
	}();
	graphics.side_queue_index = side_queue_requested && family_queue_count >= 2 ? 1u : 0u;
	std::printf("Kyty side-copy queue: %s (family %u has %u queues, KYTY_SIDE_QUEUE)\n",
	       graphics.side_queue_index != 0 ? "queue 1" : "shared with queue 0", queue_family,
	       family_queue_count);

	const std::array<float, 2> queue_priorities {1.0f, 1.0f};
	std::array<vk::DeviceQueueCreateInfo, 2> queue_create_infos {};
	auto&                      queue_create_info = queue_create_infos[0];
	queue_create_info.queueFamilyIndex = queue_family;
	queue_create_info.queueCount       = graphics.side_queue_index != 0 ? 2u : 1u;
	queue_create_info.pQueuePriorities = queue_priorities.data();
	// KYTY_UPLOAD_DMA: one queue of a transfer-only family (the copy engines), for UploadDma.
	// Not under RenderDoc, whose captures of the extra queue are not needed for analysis.
	graphics.transfer_queue_family = static_cast<uint32_t>(-1);
	if (UploadDmaRequested() && !Config::RenderDocEnabled()) {
		uint32_t count = 0;
		physical_device.getQueueFamilyProperties(&count, nullptr);
		std::vector<vk::QueueFamilyProperties> families(count);
		physical_device.getQueueFamilyProperties(&count, families.data());
		for (uint32_t family = 0; family < count; family++) {
			const auto flags = families[family].queueFlags;
			if (family != queue_family && families[family].queueCount != 0 &&
			    (flags & vk::QueueFlagBits::eTransfer) &&
			    !(flags & (vk::QueueFlagBits::eGraphics | vk::QueueFlagBits::eCompute)) &&
			    !(flags & (vk::QueueFlagBits::eVideoDecodeKHR | vk::QueueFlagBits::eVideoEncodeKHR |
			               vk::QueueFlagBits::eOpticalFlowNV))) {
				graphics.transfer_queue_family = family;
				break;
			}
		}
	}
	uint32_t queue_create_count = 1;
	if (graphics.transfer_queue_family != static_cast<uint32_t>(-1)) {
		auto& transfer            = queue_create_infos[queue_create_count++];
		transfer.queueFamilyIndex = graphics.transfer_queue_family;
		transfer.queueCount       = 1;
		transfer.pQueuePriorities = queue_priorities.data();
	}
	std::printf("Kyty upload DMA queue: %s (KYTY_UPLOAD_DMA)\n",
	            graphics.transfer_queue_family != static_cast<uint32_t>(-1)
	                ? fmt::format("family {}", graphics.transfer_queue_family).c_str()
	                : "none");

	// Chained after image_view_min_lod below, each only where enabled (MoltenVK and older drivers
	// lack them; the renderer then keeps static colour-write masks and depth-clamp-based clipping).
	vk::PhysicalDeviceColorWriteEnableFeaturesEXT color_write_ext {};
	color_write_ext.colorWriteEnable = VK_TRUE;

	vk::PhysicalDeviceDepthClipEnableFeaturesEXT depth_clip_enable {};
	depth_clip_enable.depthClipEnable = VK_TRUE;

	vk::PhysicalDeviceDepthClipControlFeaturesEXT depth_clip_control {};
	vk::PhysicalDeviceImageViewMinLodFeaturesEXT  image_view_min_lod {};
	const bool min_lod_extension = HasExtension(device_extensions, VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
	depth_clip_control.depthClipControl = VK_TRUE;

	// Indirect draws' start instance reaches the shaders as gl_BaseInstance, and byte-aligned
	// buffers use native 16-bit storage (upstream c3f496271). Both are Vulkan 1.1 features: the
	// device create info may carry VkPhysicalDeviceVulkan11Features or the older per-feature
	// structs it supersedes (ShaderDrawParameters), not both.
	auto features11                 = WindowContext::RequiredVulkan11Features();
	features11.pNext                = &depth_clip_control;
	features11.shaderDrawParameters = VK_TRUE;

	auto features12  = WindowContext::RequiredVulkan12Features();
	features12.pNext = &features11;
	// drawIndirectCount is set below, once the supported features are known.
	// KYTY_DRAW_STATS (renderDraw.cpp, diagnostic): host query resets for its statistics pools.
	if (const auto* stats = std::getenv("KYTY_DRAW_STATS"); stats != nullptr && stats[0] != '\0') {
		features12.hostQueryReset = VK_TRUE;
	}

	vk::PhysicalDeviceVulkan13Features supported_features13 {};

	const auto robustness2_ext_enabled =
	    HasExtension(device_extensions, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);

	vk::PhysicalDeviceRobustness2FeaturesEXT supported_robustness2 {};
	if (robustness2_ext_enabled) {
		supported_robustness2.pNext = supported_features13.pNext;
		supported_features13.pNext = &supported_robustness2;
	}

	const bool mesh_extension = HasExtension(device_extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME);
	vk::PhysicalDeviceMeshShaderFeaturesEXT supported_mesh {};
	supported_mesh.pNext = &supported_features13;
	vk::PhysicalDeviceFeatures2 supported_features2 {};
	supported_features2.pNext = mesh_extension ? static_cast<void*>(&supported_mesh)
	                                           : static_cast<void*>(&supported_features13);
	const bool feedback_extensions =
	    HasExtension(device_extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
	    HasExtension(device_extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
	vk::PhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT feedback_layout {};
	vk::PhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT feedback_dynamic {};
	if (feedback_extensions) {
		feedback_dynamic.pNext = supported_features2.pNext;
		feedback_layout.pNext  = &feedback_dynamic;
		supported_features2.pNext = &feedback_layout;
	}
	const bool provoking_extension =
	    HasExtension(device_extensions, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
	vk::PhysicalDeviceProvokingVertexFeaturesEXT provoking_vertex {};
	if (provoking_extension) {
		provoking_vertex.pNext = supported_features2.pNext;
		supported_features2.pNext = &provoking_vertex;
	}
	const bool index_type_uint8_extension =
	    HasExtension(device_extensions, VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME) ||
	    HasExtension(device_extensions, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME);
	vk::PhysicalDeviceIndexTypeUint8FeaturesKHR supported_index_type_uint8 {};
	if (index_type_uint8_extension) {
		supported_index_type_uint8.pNext = supported_features2.pNext;
		supported_features2.pNext        = &supported_index_type_uint8;
	}
	const bool maintenance8_extension =
	    HasExtension(device_extensions, VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
	vk::PhysicalDeviceMaintenance8FeaturesKHR supported_maintenance8 {};
	if (maintenance8_extension) {
		supported_maintenance8.pNext = supported_features2.pNext;
		supported_features2.pNext    = &supported_maintenance8;
	}
	const auto advertised_extensions = physical_device.enumerateDeviceExtensionProperties();
	RequireVulkanSuccess(advertised_extensions.result, "vkEnumerateDeviceExtensionProperties");
	const bool pipeline_library_extension =
	    HasExtension(advertised_extensions.value, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
	vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT supported_pipeline_library {};
	if (pipeline_library_extension) {
		supported_pipeline_library.pNext = supported_features2.pNext;
		supported_features2.pNext        = &supported_pipeline_library;
	}
	vk::PhysicalDeviceShaderObjectFeaturesEXT supported_shader_object {};
	if (HasExtension(advertised_extensions.value, VK_EXT_SHADER_OBJECT_EXTENSION_NAME)) {
		supported_shader_object.pNext = supported_features2.pNext;
		supported_features2.pNext = &supported_shader_object;
	}
	// Native 64-bit LDS atomics use typed views of shared memory (upstream 6799ecbc5).
	const bool workgroup_layout_extension =
	    HasExtension(device_extensions, VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME);
	vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR supported_workgroup_layout {};
	if (workgroup_layout_extension) {
		supported_workgroup_layout.pNext = supported_features2.pNext;
		supported_features2.pNext        = &supported_workgroup_layout;
	}
	vk::PhysicalDeviceVulkan12Features supported_features12 {};
	supported_features12.pNext = supported_features2.pNext;
	supported_features2.pNext  = &supported_features12;
	vk::PhysicalDeviceShaderDrawParametersFeatures supported_draw_parameters {};
	supported_draw_parameters.pNext = supported_features2.pNext;
	supported_features2.pNext       = &supported_draw_parameters;
	const bool image_atomic_int64_extension =
	    HasExtension(device_extensions, VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME);
	vk::PhysicalDeviceShaderImageAtomicInt64FeaturesEXT image_atomic_int64 {};
	if (image_atomic_int64_extension) {
		image_atomic_int64.pNext = supported_features2.pNext;
		supported_features2.pNext = &image_atomic_int64;
	}
	const bool color_write_extension =
	    HasExtension(device_extensions, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME);
	vk::PhysicalDeviceColorWriteEnableFeaturesEXT supported_color_write {};
	if (color_write_extension) {
		supported_color_write.pNext = supported_features2.pNext;
		supported_features2.pNext   = &supported_color_write;
	}
	const bool depth_clip_extension =
	    HasExtension(device_extensions, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
	vk::PhysicalDeviceDepthClipEnableFeaturesEXT supported_depth_clip {};
	if (depth_clip_extension) {
		supported_depth_clip.pNext = supported_features2.pNext;
		supported_features2.pNext  = &supported_depth_clip;
	}
	const bool conditional_rendering_extension =
	    HasExtension(device_extensions, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME);
	vk::PhysicalDeviceConditionalRenderingFeaturesEXT conditional_rendering {};
	if (conditional_rendering_extension) {
		conditional_rendering.pNext = supported_features2.pNext;
		supported_features2.pNext   = &conditional_rendering;
	}
	const bool barycentric_extension =
	    HasExtension(device_extensions, VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
	vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR supported_barycentric {};
	if (barycentric_extension) {
		supported_barycentric.pNext = supported_features2.pNext;
		supported_features2.pNext   = &supported_barycentric;
	}
	if (min_lod_extension) {
		image_view_min_lod.pNext = supported_features2.pNext;
		supported_features2.pNext = &image_view_min_lod;
	}
	physical_device.getFeatures2(&supported_features2);
	graphics.image_view_min_lod_enabled = min_lod_extension && image_view_min_lod.minLod == VK_TRUE;
	features12.shaderBufferInt64Atomics = supported_features12.shaderBufferInt64Atomics;
	const bool buffer_atomics = features12.shaderBufferInt64Atomics == VK_TRUE;
	ShaderRecompiler::Spirv::SetHostBufferInt64Atomics(buffer_atomics);
	if (!graphics.image_view_min_lod_enabled) {
		Log::WriteToConsoleAndLog("Vulkan: image view minLod unavailable, omitting view LOD clamps.\n");
	}
	if (!buffer_atomics) {
		Log::WriteToConsoleAndLog("Vulkan: shaderBufferInt64Atomics unavailable, splitting unused-result "
		                          "64-bit buffer AND/OR/XOR into pairs of 32-bit atomics.\n");
	}
	// Upstream 890393fbe: GPUs without VK_KHR_fragment_shader_barycentric (Pascal, RDNA 1) start;
	// only shaders with custom barycentric inputs then fail at pipeline creation.
	const bool barycentric_supported =
	    barycentric_extension && supported_barycentric.fragmentShaderBarycentric == VK_TRUE;
	if (!barycentric_supported) {
		Log::WriteToConsoleAndLog(
		    "WARNING: Your GPU is not fully supported (fragmentShaderBarycentric is unavailable). "
		    "Some games may render incorrectly or crash.\n");
	}
	graphics.color_write_enable_enabled =
	    color_write_extension && supported_color_write.colorWriteEnable == VK_TRUE;
	graphics.depth_clip_enable_enabled =
	    depth_clip_extension && supported_depth_clip.depthClipEnable == VK_TRUE;
	{
		void* optional = nullptr;
		if (graphics.color_write_enable_enabled) {
			color_write_ext.pNext = optional;
			optional              = &color_write_ext;
		}
		if (graphics.depth_clip_enable_enabled) {
			depth_clip_enable.pNext = optional;
			optional                = &depth_clip_enable;
		}
		if (graphics.image_view_min_lod_enabled) {
			image_view_min_lod.pNext = optional;
			optional                 = &image_view_min_lod;
		}
		depth_clip_control.pNext = optional;
	}
	LOGF("Vulkan colorWriteEnable: %s, depthClipEnable: %s\n",
	     graphics.color_write_enable_enabled ? "true" : "false (static colour-write masks)",
	     graphics.depth_clip_enable_enabled ? "true" : "false (depth clamp only without Z clipping)");
	graphics.conditional_rendering_enabled =
	    conditional_rendering_extension && conditional_rendering.conditionalRendering == VK_TRUE;
	graphics.shader_image_int64_atomics_enabled = image_atomic_int64.shaderImageInt64Atomics;
	features12.shaderSharedInt64Atomics = supported_features12.shaderSharedInt64Atomics;
	// KYTY_NATIVE_F16 (CodegenOptions::native_f16): shaderFloat16 with RoundingModeRTE and
	// SignedZeroInfNanPreserve for 16-bit floats settable apart from the 32/64-bit modes.
	if (const auto* native_f16 = std::getenv("KYTY_NATIVE_F16");
	    native_f16 != nullptr && native_f16[0] != '\0' && std::strcmp(native_f16, "0") != 0) {
		vk::PhysicalDeviceVulkan12Properties float_properties {};
		vk::PhysicalDeviceProperties2        properties {};
		properties.pNext = &float_properties;
		physical_device.getProperties2(&properties);
		using Independence = vk::ShaderFloatControlsIndependence;
		const bool native_half =
		    supported_features12.shaderFloat16 == VK_TRUE &&
		    float_properties.shaderRoundingModeRTEFloat16 == VK_TRUE &&
		    float_properties.shaderSignedZeroInfNanPreserveFloat16 == VK_TRUE &&
		    float_properties.roundingModeIndependence == Independence::eAll &&
		    float_properties.denormBehaviorIndependence != Independence::eNone;
		if (native_half) {
			features12.shaderFloat16 = VK_TRUE;
		}
		ShaderRecompiler::SetHostNativeHalf(native_half);
		LOGF("Vulkan native f16 (KYTY_NATIVE_F16): %s\n", native_half ? "true" : "false (device lacks it)");
	}
	vk::PhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR workgroup_layout {};
	workgroup_layout.workgroupMemoryExplicitLayout =
	    supported_workgroup_layout.workgroupMemoryExplicitLayout;
	if (workgroup_layout_extension) {
		workgroup_layout.pNext = features12.pNext;
		features12.pNext       = &workgroup_layout;
	}
	if (!features12.shaderSharedInt64Atomics || !workgroup_layout.workgroupMemoryExplicitLayout) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "WARNING: Native 64-bit LDS atomics are unavailable: shaderSharedInt64Atomics={}, "
		    "workgroupMemoryExplicitLayout={}. Continuing with the selected Vulkan device.\n",
		    features12.shaderSharedInt64Atomics != VK_FALSE,
		    workgroup_layout.workgroupMemoryExplicitLayout != VK_FALSE));
	}
	graphics.maintenance8_enabled =
	    maintenance8_extension && supported_maintenance8.maintenance8 == VK_TRUE;
	LOGF("Vulkan maintenance8 (depth/color image copies): %s\n",
	     graphics.maintenance8_enabled ? "true" : "false");
	// Graphics pipeline libraries need fast linking: without it a link is a full compile.
	bool library_fast_linking = false;
	if (pipeline_library_extension &&
	    supported_pipeline_library.graphicsPipelineLibrary == VK_TRUE) {
		vk::PhysicalDeviceGraphicsPipelineLibraryPropertiesEXT library_properties {};
		vk::PhysicalDeviceProperties2                          properties {};
		properties.pNext = &library_properties;
		physical_device.getProperties2(&properties);
		library_fast_linking = library_properties.graphicsPipelineLibraryFastLinking == VK_TRUE;
	}
	graphics.pipeline_library_enabled = library_fast_linking &&
	    HasExtension(device_extensions, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
	// Only used by the driver-cache probes of the library path and KYTY_PIPELINE_FAST_FIRST; the
	// default device stays unchanged.
	// KYTY_PIPELINE_SKIP_PROBE=1 needs it too: without the feature the probe was silently off (the
	// GT7 preset turns fast-first off, so nothing else asked for it).
	const bool skip_probe_requested = [] {
		const auto* value = std::getenv("KYTY_PIPELINE_SKIP_PROBE");
		return value != nullptr && *value != '\0' && std::strcmp(value, "0") != 0;
	}();
	graphics.pipeline_creation_cache_control_enabled =
	    (graphics.pipeline_library_enabled || skip_probe_requested ||
	     Libs::Graphics::PipelineFastFirstRequested(graphics.GetPhysicalDeviceProperties().vendorID)) &&
	    supported_features13.pipelineCreationCacheControl == VK_TRUE;
	LOGF("Vulkan pipeline support: GPL extension=%s, feature=%s, fast linking=%s, cache control=%s\n",
	     pipeline_library_extension ? "true" : "false",
	     supported_pipeline_library.graphicsPipelineLibrary ? "true" : "false",
	     library_fast_linking ? "true" : "false",
	     supported_features13.pipelineCreationCacheControl ? "true" : "false");
	LOGF("Vulkan graphics pipeline library enabled: %s, pipeline creation cache control enabled: %s\n",
	     graphics.pipeline_library_enabled ? "true" : "false",
	     graphics.pipeline_creation_cache_control_enabled ? "true" : "false");
	LOGF("Vulkan shader object support: %s (renderer uses pipelines)\n",
	     supported_shader_object.shaderObject ? "true" : "false");
	// Indirect mesh draws launch their records' groups from a task shader (upstream abc509d33).
	graphics.mesh_shader_enabled =
	    mesh_extension && supported_mesh.meshShader && supported_mesh.taskShader;
	if (!graphics.mesh_shader_enabled) {
		// Not a reason to reject the device: games without mesh (NGG) shaders still run.
		Log::WriteToConsoleAndLog(fmt::format(
		    "WARNING: the GPU \"{}\" has no mesh shaders ({}). Games that draw with mesh (NGG) "
		    "shaders stop at their first such draw; other games are not affected.\n",
		    graphics.GetPhysicalDeviceProperties().deviceName.data(),
		    mesh_extension ? "VK_EXT_mesh_shader without the meshShader feature"
		                   : "no VK_EXT_mesh_shader"));
	}
	// Optional: native indirect draws fall back to CPU-read arguments without these.
	graphics.draw_indirect_first_instance_enabled =
	    supported_features2.features.drawIndirectFirstInstance == VK_TRUE;
	graphics.multi_draw_indirect_enabled =
	    supported_features2.features.multiDrawIndirect == VK_TRUE;
	graphics.draw_indirect_count_enabled = supported_features12.drawIndirectCount == VK_TRUE;
	graphics.sampler_filter_minmax_enabled = supported_features12.samplerFilterMinmax == VK_TRUE;
	graphics.storage_buffer_array_non_uniform_indexing_enabled =
	    supported_features12.shaderStorageBufferArrayNonUniformIndexing == VK_TRUE;
	LOGF("Vulkan storage-buffer array non-uniform indexing: %s (optional)\n",
	     graphics.storage_buffer_array_non_uniform_indexing_enabled ? "true" : "false");
	LOGF("Vulkan sampler min/max reduction: %s\n",
	     graphics.sampler_filter_minmax_enabled ? "true" : "false");
	graphics.index_type_uint8_enabled =
	    index_type_uint8_extension && supported_index_type_uint8.indexTypeUint8 == VK_TRUE;
	LOGF("Vulkan indirect draws: firstInstance=%s multiDraw=%s count=%s indexUint8=%s\n",
	     graphics.draw_indirect_first_instance_enabled ? "true" : "false",
	     graphics.multi_draw_indirect_enabled ? "true" : "false",
	     graphics.draw_indirect_count_enabled ? "true" : "false",
	     graphics.index_type_uint8_enabled ? "true" : "false");

	vk::PhysicalDeviceSubgroupSizeControlProperties subgroup_size_control {};

	vk::PhysicalDeviceVulkan11Properties properties11 {};
	properties11.pNext = &subgroup_size_control;

	vk::PhysicalDeviceVulkan12Properties properties12 {};
	properties12.pNext = &properties11;

	vk::PhysicalDeviceRobustness2PropertiesEXT robustness2_properties {};
	vk::PhysicalDeviceProperties2 properties2 {};
	properties2.pNext = &properties12;

	if (graphics.mesh_shader_enabled) {
		subgroup_size_control.pNext = &graphics.mesh_shader_properties;
	}
	if (robustness2_ext_enabled) {
		robustness2_properties.pNext = properties2.pNext;
		properties2.pNext            = &robustness2_properties;
	}
	physical_device.getProperties2(&properties2);
	ConfigureShaderFloatControls(properties12);
	// Bindless images (Senaxx): descriptor indexing with update-after-bind sampled images, enabled
	// when supported and KYTY_BINDLESS=1 (default off in this line; the Insomniac title presets turn it on). The recompiler learns it before any shader compiles;
	// nothing else is created until a program samples bindless images (BindlessTable).
	{
		const char* setting   = std::getenv("KYTY_BINDLESS");
		const bool  requested = setting != nullptr && setting[0] != '\0' && std::strcmp(setting, "0") != 0;
		const bool  supported =
		    supported_features12.runtimeDescriptorArray == VK_TRUE &&
		    supported_features12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE &&
		    supported_features12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE &&
		    supported_features12.descriptorBindingPartiallyBound == VK_TRUE &&
		    supported_features12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
		// Set 1 holds four arrays; set 0's own images count against the same per-stage limits.
		const uint32_t limit = std::min({properties12.maxDescriptorSetUpdateAfterBindSampledImages,
		                                 properties12.maxPerStageDescriptorUpdateAfterBindSampledImages,
		                                 properties12.maxPerStageUpdateAfterBindResources});
		constexpr uint32_t SetZeroMargin = 4096;
		const uint32_t     usable        = limit > SetZeroMargin ? limit - SetZeroMargin : 0u;
		graphics.bindless_enabled = requested && supported && usable / 4u > 3u;
		graphics.bindless_max_sampled_images = graphics.bindless_enabled ? usable : 0u;
		graphics.bindless_max_samplers =
		    graphics.bindless_enabled
		        ? std::min(properties12.maxDescriptorSetUpdateAfterBindSamplers,
		                   properties12.maxPerStageDescriptorUpdateAfterBindSamplers)
		        : 0u;
		if (graphics.bindless_enabled) {
			features12.runtimeDescriptorArray                       = VK_TRUE;
			features12.shaderSampledImageArrayNonUniformIndexing    = VK_TRUE;
			features12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
			features12.descriptorBindingPartiallyBound              = VK_TRUE;
			features12.descriptorBindingUpdateUnusedWhilePending    = VK_TRUE;
		}
		ShaderRecompiler::IR::SetBindlessImagesEnabled(graphics.bindless_enabled);
		LOGF("Vulkan bindless images: %s (update-after-bind sampled images %u)\n",
		     graphics.bindless_enabled ? "enabled"
		     : !requested             ? "disabled (KYTY_BINDLESS=0)"
		                              : "unsupported",
		     limit);
	}
	// robustBufferAccess2 (enabled below whenever supported) makes a storage-buffer load return 0
	// when any byte lies past the descriptor range rounded up to this alignment; at 1 byte that is
	// exactly the shaders' own dword bounds check, which they can then leave to the device.
	{
		ShaderRecompiler::Spirv::HostBufferRobustness robustness {};
		robustness.storage_dword_loads_return_zero =
		    robustness2_ext_enabled && supported_robustness2.robustBufferAccess2 == VK_TRUE &&
		    robustness2_properties.robustStorageBufferAccessSizeAlignment == 1u;
		// Upstream ee034be4b: the same condition lets the recompiler drop store and subword-load
		// bounds checks (Profile::robust_buffer_access).
		graphics.robust_buffer_access_enabled = robustness.storage_dword_loads_return_zero;
		// KYTY_UNIFORM_BUFFERS: uniform ranges are bound in whole dwords. The device checks bounds
		// in units of this alignment (16 on NVIDIA): a constant read in the last partial unit past
		// a V#'s end may return the buffer's bytes instead of 0; reads beyond it return 0. The
		// dword arrays need the standard layout.
		robustness.uniform_dword_loads_return_zero =
		    robustness2_ext_enabled && supported_robustness2.robustBufferAccess2 == VK_TRUE &&
		    robustness2_properties.robustUniformBufferAccessSizeAlignment <= 16u &&
		    supported_features12.uniformBufferStandardLayout == VK_TRUE;
		LOGF("Vulkan robustness: uniform alignment=%u constant buffers=%s\n",
		     static_cast<unsigned>(robustness2_properties.robustUniformBufferAccessSizeAlignment),
		     robustness.uniform_dword_loads_return_zero ? "uniform" : "storage");
		ShaderRecompiler::Spirv::SetHostBufferRobustness(robustness);
		LOGF("Vulkan robustness: robustBufferAccess2=%s storage alignment=%" PRIu64
		     " shader dword bounds checks=%s\n",
		     robustness2_ext_enabled && supported_robustness2.robustBufferAccess2 == VK_TRUE
		         ? "true"
		         : "false",
		     static_cast<uint64_t>(robustness2_properties.robustStorageBufferAccessSizeAlignment),
		     robustness.storage_dword_loads_return_zero ? "device" : "shader");
	}
	// KYTY_BUFFER_PAIR_ATOMIC: 64-bit buffer atomics (when supported)
	// on bindings that start 8-byte aligned.
	{
		const auto alignment = properties2.properties.limits.minStorageBufferOffsetAlignment;
		const bool pairs     = supported_features12.shaderBufferInt64Atomics == VK_TRUE &&
		                   alignment != 0u && alignment % 8u == 0u;
		ShaderRecompiler::Spirv::SetHostBufferPairAtomics(pairs);
		LOGF("Vulkan buffer pair atomics: %s (storage offset alignment %" PRIu64 ")\n",
		     pairs ? "yes" : "no", static_cast<uint64_t>(alignment));
	}
	// KYTY_COHERENT_LOAD_ACQUIRE=auto (GT7 fork 171338e72): NVIDIA reloads coherent loads without a
	// barrier, AMD's drivers need one (SpirvEmitter.h).
	{
		constexpr uint32_t NvidiaVendorId = 0x10deu;
		ShaderRecompiler::Spirv::SetCoherentLoadVendorDefault(properties2.properties.vendorID !=
		                                                      NvidiaVendorId);
		const auto mode = ShaderRecompiler::Spirv::GetCoherentLoadMode();
		if (mode != ShaderRecompiler::Spirv::CoherentLoadMode::Plain) {
			LOGF("Vulkan coherent loads: made as %s (KYTY_COHERENT_LOAD_MODE / _ACQUIRE)\n",
			     ShaderRecompiler::Spirv::CoherentLoadModeName(mode));
		}
	}
	// Codegen switches with the value "nvidia" (CodegenOptions.h).
	ShaderRecompiler::ApplyHostVendor(properties2.properties.vendorID);
	// KYTY_MESH_LAYER=drop|amd (default keep; GT7 fork 67d59fe29): mesh shaders without their Layer
	// output, on any GPU or on an AMD GPU only, whose Windows driver crashed making those pipelines.
	{
		constexpr uint32_t AmdVendorId = 0x1002u;
		const char*        value       = std::getenv("KYTY_MESH_LAYER");
		const std::string_view setting(value != nullptr ? value : "");
		const bool drop = setting == "drop" ||
		                  (setting == "amd" && properties2.properties.vendorID == AmdVendorId);
		ShaderRecompiler::Spirv::SetHostMeshLayerDrop(drop);
		if (drop || !setting.empty()) {
			LOGF("Mesh shaders: their Layer output is %s (KYTY_MESH_LAYER=%s)\n",
			     drop ? "left out" : "kept", value);
		}
	}
	// Optional: IMAGE_SAMPLE*_CL clamps become the MinLod image operand.
	const bool shader_resource_min_lod =
	    supported_features2.features.shaderResourceMinLod == VK_TRUE;
	// Derivatives in compute shaders (IMAGE_GET_LOD): VK_KHR_compute_shader_derivatives, else the NV
	// extension (one feature structure for both); the emitter declares the matching SPIR-V extension.
	// Without either, such a shader keeps the KHR declaration and is named when it is compiled.
	vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR compute_derivatives {};
	const bool derivatives_khr =
	    HasExtension(device_extensions, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
	const bool derivatives_nv =
	    HasExtension(device_extensions, VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
	if (derivatives_khr || derivatives_nv) {
		vk::PhysicalDeviceComputeShaderDerivativesFeaturesKHR supported_derivatives {};
		vk::PhysicalDeviceFeatures2                           derivatives_query {};
		derivatives_query.pNext = &supported_derivatives;
		physical_device.getFeatures2(&derivatives_query);
		compute_derivatives.computeDerivativeGroupQuads =
		    supported_derivatives.computeDerivativeGroupQuads;
		// KYTY_IMPLICIT_LOD_STAGES: the RDNA2 compute quad is four consecutive lanes.
		if (compute_derivatives.computeDerivativeGroupQuads == VK_TRUE) {
			compute_derivatives.computeDerivativeGroupLinear =
			    supported_derivatives.computeDerivativeGroupLinear;
		}
	}
	ShaderRecompiler::Spirv::SetHostComputeDerivativesLinear(
	    compute_derivatives.computeDerivativeGroupLinear == VK_TRUE);
	// KYTY_POPS_INTERLOCK: POPS pixel shaders run their ordered section as a pixel-ordered
	// fragment shader interlock.
	vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT fragment_interlock {};
	if (HasExtension(device_extensions, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME)) {
		vk::PhysicalDeviceFragmentShaderInterlockFeaturesEXT supported_interlock {};
		vk::PhysicalDeviceFeatures2                          interlock_query {};
		interlock_query.pNext = &supported_interlock;
		physical_device.getFeatures2(&interlock_query);
		fragment_interlock.fragmentShaderPixelInterlock = supported_interlock.fragmentShaderPixelInterlock;
	}
	ShaderRecompiler::Spirv::SetHostFragmentInterlock(fragment_interlock.fragmentShaderPixelInterlock ==
	                                                  VK_TRUE);
	// KYTY_SRGB8_VIEW: sampled 8 sRGB textures read through an R8_SRGB view when it filters.
	const bool r8_srgb_filter = static_cast<bool>(
	    physical_device.getFormatProperties(vk::Format::eR8Srgb).optimalTilingFeatures &
	    vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
	Prospero::SetSrgb8ViewSupported(r8_srgb_filter);
	// Upstream e914ec6db: 8 and 8_8 sRGB textures decode through sRGB views when they filter.
	graphics.r8_srgb_views   = graphics.SamplesFiltered(vk::Format::eR8Srgb);
	graphics.r8g8_srgb_views = graphics.SamplesFiltered(vk::Format::eR8G8Srgb);
	LOGF("Vulkan fragment shader pixel interlock (POPS): %s; compute derivative group linear: %s; "
	     "R8_SRGB filtering: %s\n",
	     fragment_interlock.fragmentShaderPixelInterlock == VK_TRUE ? "yes" : "no",
	     compute_derivatives.computeDerivativeGroupLinear == VK_TRUE ? "yes" : "no",
	     r8_srgb_filter ? "yes" : "no");
	{
		namespace Spirv = ShaderRecompiler::Spirv;
		const auto derivatives = compute_derivatives.computeDerivativeGroupQuads != VK_TRUE
		                             ? Spirv::HostComputeDerivatives::None
		                         : derivatives_khr ? Spirv::HostComputeDerivatives::Khr
		                                           : Spirv::HostComputeDerivatives::Nv;
		Spirv::SetHostImageFeatures(
		    {.min_lod = shader_resource_min_lod, .compute_derivatives = derivatives});
		LOGF("Vulkan compute shader derivatives (IMAGE_GET_LOD): %s\n",
		     derivatives == Spirv::HostComputeDerivatives::Khr
		         ? VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
		     : derivatives == Spirv::HostComputeDerivatives::Nv
		         ? VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
		         : "unavailable (compute shaders that need them are named when compiled)");
	}
	LOGF("Vulkan shaderResourceMinLod (IMAGE_SAMPLE*_CL): %s\n",
	     shader_resource_min_lod ? "true" : "false");
	// S_MEMREALTIME (KYTY_REALTIME_CLOCK): the device clock, else the subgroup clock, else the
	// placeholder UINT64_MAX. Without a clock a guest spin-wait timed by S_MEMREALTIME never ends.
	vk::PhysicalDeviceShaderClockFeaturesKHR shader_clock {};
	{
		namespace Spirv = ShaderRecompiler::Spirv;
		Spirv::HostShaderClock clock {};
		if (HasExtension(device_extensions, VK_KHR_SHADER_CLOCK_EXTENSION_NAME)) {
			vk::PhysicalDeviceShaderClockFeaturesKHR supported_clock {};
			vk::PhysicalDeviceFeatures2              clock_query {};
			clock_query.pNext = &supported_clock;
			physical_device.getFeatures2(&clock_query);
			shader_clock.shaderSubgroupClock = supported_clock.shaderSubgroupClock;
			shader_clock.shaderDeviceClock   = supported_clock.shaderDeviceClock;
			clock.scope = supported_clock.shaderDeviceClock     ? Spirv::HostClockScope::Device
			              : supported_clock.shaderSubgroupClock ? Spirv::HostClockScope::Subgroup
			                                                    : Spirv::HostClockScope::None;
		}
		const double period = properties2.properties.limits.timestampPeriod;
		// KYTY_MEMREALTIME_EXACT=1 (default off): divide a fast clock to 100 MHz (SpirvEmitter.h).
		const char* exact_env = std::getenv("KYTY_MEMREALTIME_EXACT");
		const bool  exact     = exact_env != nullptr && std::strcmp(exact_env, "1") == 0;
		const auto  scale     = Spirv::RealtimeClockScale(period, exact);
		clock.shift           = scale.shift;
		clock.divisor         = scale.divisor;
		Spirv::SetHostShaderClock(clock);
		const bool requested = ShaderRecompiler::GetCodegenOptions().realtime_clock;
		std::printf("Kyty shader clock (S_MEMREALTIME, KYTY_REALTIME_CLOCK): %s; timestamp period "
		            "%.3f ns, shift %d, divisor %u\n",
		            !requested                                      ? "off (placeholder)"
		            : clock.scope == Spirv::HostClockScope::Device   ? "device clock"
		            : clock.scope == Spirv::HostClockScope::Subgroup ? "subgroup clock"
		                                                             : "none (placeholder)",
		            period, clock.shift, clock.divisor);
		if (requested && clock.scope == Spirv::HostClockScope::Subgroup) {
			Log::WriteToConsoleAndLog("Warning: the Vulkan device has no shaderDeviceClock; "
			                          "S_MEMREALTIME reads the subgroup clock\n");
		} else if (requested && clock.scope == Spirv::HostClockScope::None) {
			Log::WriteToConsoleAndLog("Warning: the Vulkan device has no shader clock "
			                          "(VK_KHR_shader_clock); S_MEMREALTIME returns the placeholder "
			                          "UINT64_MAX, so guest timed waits may not end\n");
		}
	}

	graphics.subgroup_size                 = properties11.subgroupSize;
	graphics.min_subgroup_size             = subgroup_size_control.minSubgroupSize;
	graphics.max_subgroup_size             = subgroup_size_control.maxSubgroupSize;
	// KYTY_FUNCTION_ARRAY_SHRINK bounds SubgroupLocalInvocationId by the largest subgroup.
	SpirvLocalArrays::SetMaxSubgroupSize(
	    std::max(properties11.subgroupSize, subgroup_size_control.maxSubgroupSize));
	graphics.required_subgroup_size_stages = subgroup_size_control.requiredSubgroupSizeStages;
	graphics.compute_subgroup_size_control_enabled =
	    supported_features13.subgroupSizeControl == VK_TRUE &&
	    (graphics.required_subgroup_size_stages & vk::ShaderStageFlagBits::eCompute) &&
	    subgroup_size_control.minSubgroupSize <= 64 &&
	    subgroup_size_control.maxSubgroupSize >= 64;
	graphics.subgroup_size_control_enabled =
	    graphics.compute_subgroup_size_control_enabled ||
	    (supported_features13.subgroupSizeControl == VK_TRUE &&
	     subgroup_size_control.minSubgroupSize < subgroup_size_control.maxSubgroupSize);
	// KYTY_COMPUTE_WAVE64=0 (diagnostic, default 1): wave64 compute programs take the two-lanes-per-
	// invocation path on required 32-wide subgroups, as on NVIDIA, instead of native 64-wide ones.
	// Only where compute pipelines can require 32 (DeviceCompat::ComputeSubgroupSize then does).
	if (const auto* wave64 = std::getenv("KYTY_COMPUTE_WAVE64");
	    wave64 != nullptr && std::strcmp(wave64, "0") == 0) {
		const bool can_require_32 =
		    graphics.subgroup_size_control_enabled &&
		    (graphics.required_subgroup_size_stages & vk::ShaderStageFlagBits::eCompute) &&
		    subgroup_size_control.minSubgroupSize <= 32 && subgroup_size_control.maxSubgroupSize >= 32 &&
		    subgroup_size_control.minSubgroupSize < subgroup_size_control.maxSubgroupSize;
		if (can_require_32) {
			graphics.compute_subgroup_size_control_enabled = false;
			graphics.compute_wave64_split                  = true;
		}
		std::printf("Kyty compute wave64 (KYTY_COMPUTE_WAVE64=0): %s\n",
		            can_require_32 ? "two guest lanes per invocation on required 32-wide subgroups"
		                           : "unchanged, the device cannot require 32-wide compute subgroups");
		std::fflush(stdout);
	}
	// KYTY_LANE_LOCAL (CodegenOptions.h): wave64 compute programs run on 32-wide subgroups (no native
	// wave64), and every such subgroup is exactly 32 lanes: a fixed size of 32 (NVIDIA), or compute
	// pipelines that require 32 (DeviceCompat::ComputeSubgroupSize).
	{
		const bool fixed_32 = subgroup_size_control.minSubgroupSize == 32u &&
		                      subgroup_size_control.maxSubgroupSize == 32u && properties11.subgroupSize == 32u;
		const bool required_32 =
		    graphics.subgroup_size_control_enabled &&
		    (graphics.required_subgroup_size_stages & vk::ShaderStageFlagBits::eCompute) &&
		    subgroup_size_control.minSubgroupSize <= 32u && subgroup_size_control.maxSubgroupSize >= 32u;
		ShaderRecompiler::SetHostComputeSubgroups32(!graphics.compute_subgroup_size_control_enabled &&
		                                            (fixed_32 || required_32));
	}
	{
		// KYTY_WAVE32_CLUSTERS: the stages whose wave32 programs can share a host subgroup with a
		// second guest wave (a default size above 32 the pipeline cannot narrow; vertex-like stages
		// never require a size).
		namespace Spirv = ShaderRecompiler::Spirv;
		const bool wide = graphics.subgroup_size > 32u;
		const Spirv::HostWaveClusters clusters {
		    .vertex = wide,
		    .pixel  = wide && graphics.GraphicsSubgroupSize(vk::ShaderStageFlagBits::eFragment, 32u) == 0u,
		    .mesh   = wide && graphics.GraphicsSubgroupSize(vk::ShaderStageFlagBits::eMeshEXT, 32u) == 0u};
		Spirv::SetHostWaveClusters(clusters);
		if (wide) {
			const auto mode = ShaderRecompiler::GetCodegenOptions().wave32_clusters;
			std::printf("Kyty wave32 clusters (KYTY_WAVE32_CLUSTERS=%s): %u-wide host subgroups; wave32 "
			            "vertex/pixel/mesh programs keep their own 32 lanes in %s%s%s\n",
			            mode == ShaderRecompiler::Wave32Clusters::Off     ? "0, OFF"
			            : mode == ShaderRecompiler::Wave32Clusters::Force ? "force"
			                                                              : "auto",
			            graphics.subgroup_size, clusters.vertex ? "vertex " : "",
			            clusters.pixel ? "pixel " : "", clusters.mesh ? "mesh" : "");
			std::fflush(stdout);
		}
	}

	LOGF("Vulkan subgroup: default=%u min=%u max=%u stages=0x%08x size_control=%s wave64=%s\n",
	     graphics.subgroup_size, graphics.min_subgroup_size, graphics.max_subgroup_size,
	     static_cast<vk::ShaderStageFlags::MaskType>(graphics.required_subgroup_size_stages),
	     graphics.compute_subgroup_size_control_enabled ? "true" : "false",
	     graphics.SupportsComputeWave64() ? "true" : "false");
	graphics.provoking_vertex_last_enabled = provoking_extension && provoking_vertex.provokingVertexLast;
	graphics.attachment_feedback_loop_enabled =
	    feedback_extensions && feedback_layout.attachmentFeedbackLoopLayout &&
	    feedback_dynamic.attachmentFeedbackLoopDynamicState;
	// KYTY_NO_FEEDBACK_LOOP=1 (debug, default off): the device reports attachment feedback loops as
	// unavailable, as one without the extensions does (pipeline list tests on another card type).
	if (const auto* off = std::getenv("KYTY_NO_FEEDBACK_LOOP"); off != nullptr && off[0] == '1') {
		graphics.attachment_feedback_loop_enabled = false;
	}
	LOGF("Vulkan depth feedback support: %s\n",
	     graphics.attachment_feedback_loop_enabled ? "true" : "false");
	if (graphics.mesh_shader_enabled) {
		LOGF("Vulkan MeshEXT: invocations=%u vertices=%u primitives=%u shared=%u\n",
		     graphics.mesh_shader_properties.maxMeshWorkGroupInvocations,
		     graphics.mesh_shader_properties.maxMeshOutputVertices,
		     graphics.mesh_shader_properties.maxMeshOutputPrimitives,
		     graphics.mesh_shader_properties.maxMeshSharedMemorySize);
	}
	PrintGpuCapabilities(graphics, properties2.properties, properties11, properties12,
	                     subgroup_size_control, supported_features2.features, supported_features12,
	                     supported_features13, robustness2_ext_enabled ? &supported_robustness2 : nullptr,
	                     workgroup_layout_extension &&
	                         supported_workgroup_layout.workgroupMemoryExplicitLayout == VK_TRUE);
	// VulkanFindPhysicalDevice already checked the required creation features, the three below
	// included (a device without them is not chosen); shaderDrawParameters is checked here only.
	EXIT_NOT_IMPLEMENTED(supported_features2.features.shaderInt64 != VK_TRUE);
	EXIT_NOT_IMPLEMENTED(supported_features2.features.vertexPipelineStoresAndAtomics != VK_TRUE);
	EXIT_NOT_IMPLEMENTED(supported_features2.features.dualSrcBlend != VK_TRUE);
	EXIT_NOT_IMPLEMENTED(supported_draw_parameters.shaderDrawParameters != VK_TRUE);
	vk::PhysicalDeviceFeatures device_features {};
	device_features.fragmentStoresAndAtomics = VK_TRUE;
	device_features.samplerAnisotropy        = VK_TRUE;
	device_features.robustBufferAccess       = VK_TRUE;
#if !defined(__APPLE__)
	device_features.depthBounds = VK_TRUE; // unsupported by MoltenVK
	device_features.depthClamp  = VK_TRUE;
#endif
	device_features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
	// Optional typed storage-image formats used by the native FidelityFX compute effects.
	device_features.shaderStorageImageExtendedFormats =
	    supported_features2.features.shaderStorageImageExtendedFormats;
	graphics.storage_image_extended_formats_enabled =
	    device_features.shaderStorageImageExtendedFormats == VK_TRUE;
	// Optional: TileManager::TileFromImage reads native images through format-less storage views.
	device_features.shaderStorageImageReadWithoutFormat =
	    supported_features2.features.shaderStorageImageReadWithoutFormat;
	graphics.storage_image_read_without_format_enabled =
	    device_features.shaderStorageImageReadWithoutFormat == VK_TRUE;
	device_features.shaderImageGatherExtended            = VK_TRUE;
	device_features.shaderResourceMinLod = shader_resource_min_lod ? VK_TRUE : VK_FALSE;
	device_features.independentBlend                     = VK_TRUE;
	device_features.dualSrcBlend                         = VK_TRUE;
	device_features.tessellationShader                   = VK_TRUE;
	device_features.sampleRateShading                    = VK_TRUE;
	device_features.depthBiasClamp                       = VK_TRUE;
	device_features.shaderClipDistance                   = VK_TRUE;
	device_features.shaderCullDistance = supported_features2.features.shaderCullDistance;
	const bool cull_distance = device_features.shaderCullDistance == VK_TRUE;
	ShaderRecompiler::Spirv::SetHostCullDistance(cull_distance);
	if (!cull_distance) {
		Log::WriteToConsoleAndLog("Vulkan: shaderCullDistance unavailable; omitting shader cull-distance "
		                          "exports (clip distances retained).\n");
	}
	device_features.largePoints                          = VK_TRUE;
	device_features.multiViewport                        = VK_TRUE;
	device_features.fillModeNonSolid = supported_features2.features.fillModeNonSolid;
	graphics.fill_mode_non_solid_enabled = device_features.fillModeNonSolid == VK_TRUE;
	device_features.vertexPipelineStoresAndAtomics       = VK_TRUE;
	graphics.sample_rate_shading_enabled                 = true;
	device_features.shaderInt64 = VK_TRUE;
	device_features.occlusionQueryPrecise = supported_features2.features.occlusionQueryPrecise;
	if (const auto* stats = std::getenv("KYTY_DRAW_STATS"); stats != nullptr && stats[0] != '\0') {
		device_features.pipelineStatisticsQuery = supported_features2.features.pipelineStatisticsQuery;
	}
	device_features.drawIndirectFirstInstance =
	    graphics.draw_indirect_first_instance_enabled ? VK_TRUE : VK_FALSE;
	device_features.multiDrawIndirect = graphics.multi_draw_indirect_enabled ? VK_TRUE : VK_FALSE;
	graphics.precise_occlusion_enabled = device_features.occlusionQueryPrecise == VK_TRUE;
	// KYTY_BDA_PAGETABLE_SPARSE=1 (default off): the BDA page table (BufferCache, 512 MiB for the
	// 40-bit guest address space, almost all of it zero) becomes a sparse residency buffer with
	// memory only behind the entries of registered buffers. Needs unbound ranges to read as zero.
	// KytyPlus: retain int22's sparse path on other GPUs and titles. Astro Bot's
	// AMD-specific preset requests the dense page table, equivalent to the
	// verified KYTY_BDA_PAGETABLE_SPARSE=0 test on Radeon 780M.
	const auto* dense_amd = std::getenv("KYTY_AMD_DENSE_BDA");
	const bool force_dense_amd = physical_device.getProperties().vendorID == 0x1002 &&
	                             dense_amd != nullptr && std::strcmp(dense_amd, "1") == 0;
	if (force_dense_amd) {
		Log::WriteToConsoleAndLog("KytyPlus: AMD dense BDA page-table workaround active (512 MiB + 64 KiB).\n");
	}
	if (const auto* sparse = std::getenv("KYTY_BDA_PAGETABLE_SPARSE");
	    !force_dense_amd && sparse != nullptr && std::strcmp(sparse, "1") == 0) {
		uint32_t count = 0;
		physical_device.getQueueFamilyProperties(&count, nullptr);
		std::vector<vk::QueueFamilyProperties> families(count);
		physical_device.getQueueFamilyProperties(&count, families.data());
		const bool queue_binds = queue_family < count &&
		                         static_cast<bool>(families[queue_family].queueFlags &
		                                           vk::QueueFlagBits::eSparseBinding);
		const auto strict = physical_device.getProperties().sparseProperties.residencyNonResidentStrict;
		graphics.sparse_residency_buffer_enabled =
		    supported_features2.features.sparseBinding == VK_TRUE &&
		    supported_features2.features.sparseResidencyBuffer == VK_TRUE && strict == VK_TRUE &&
		    queue_binds;
		LOGF("BDA page table sparse residency (KYTY_BDA_PAGETABLE_SPARSE): %s (sparseBinding=%u "
		     "sparseResidencyBuffer=%u residencyNonResidentStrict=%u queue=%u)\n",
		     graphics.sparse_residency_buffer_enabled ? "on" : "unavailable",
		     static_cast<uint32_t>(supported_features2.features.sparseBinding),
		     static_cast<uint32_t>(supported_features2.features.sparseResidencyBuffer),
		     static_cast<uint32_t>(strict), queue_binds ? 1u : 0u);
		if (graphics.sparse_residency_buffer_enabled) {
			device_features.sparseBinding         = VK_TRUE;
			device_features.sparseResidencyBuffer = VK_TRUE;
		}
	}
	// KYTY_TEXTURE_SPARSE_RESIDENCY=1|auto (default off; auto in u59-preset.json: on below the 16 GB
	// class, common/textureSparseResidency.h): a partially resident texture (only the levels its
	// views can sample are resident, KYTY_TEXTURE_RESIDENT_MIPS) is a sparse residency image with
	// memory only behind those levels instead of a full native mip chain (GraphicContext). Resolved
	// here once: every later reader (TextureCache, the side-queue binds) uses
	// graphics.sparse_residency_image_enabled.
	{
		namespace Sparse        = Common::TextureSparseResidency;
		const auto* sparse      = std::getenv("KYTY_TEXTURE_SPARSE_RESIDENCY");
		const auto  sparse_mode = Sparse::Parse(sparse);
		const auto  memory      = physical_device.getMemoryProperties();
		uint64_t    vram_heap   = 0;
		for (uint32_t heap = 0; heap < memory.memoryHeapCount; heap++) {
			if (memory.memoryHeaps[heap].flags & vk::MemoryHeapFlagBits::eDeviceLocal) {
				vram_heap = std::max<uint64_t>(vram_heap, memory.memoryHeaps[heap].size);
			}
		}
		bool available = false;
		if (Sparse::Requested(sparse_mode, vram_heap)) {
			uint32_t count = 0;
			physical_device.getQueueFamilyProperties(&count, nullptr);
			std::vector<vk::QueueFamilyProperties> families(count);
			physical_device.getQueueFamilyProperties(&count, families.data());
			const bool queue_binds = queue_family < count &&
			                         static_cast<bool>(families[queue_family].queueFlags &
			                                           vk::QueueFlagBits::eSparseBinding);
			const auto sparse_properties = physical_device.getProperties().sparseProperties;
			available = supported_features2.features.sparseBinding == VK_TRUE &&
			            supported_features2.features.sparseResidencyImage2D == VK_TRUE &&
			            sparse_properties.residencyNonResidentStrict == VK_TRUE && queue_binds;
			LOGF("Texture sparse residency support: sparseBinding=%u sparseResidencyImage2D=%u "
			     "residencyNonResidentStrict=%u standard2DBlockShape=%u queue=%u\n",
			     static_cast<uint32_t>(supported_features2.features.sparseBinding),
			     static_cast<uint32_t>(supported_features2.features.sparseResidencyImage2D),
			     static_cast<uint32_t>(sparse_properties.residencyNonResidentStrict),
			     static_cast<uint32_t>(sparse_properties.residencyStandard2DBlockShape),
			     queue_binds ? 1u : 0u);
		}
		graphics.sparse_residency_image_enabled = available;
		Log::WriteToConsoleAndLog(Sparse::Describe(sparse, sparse_mode, vram_heap, available));
		if (graphics.sparse_residency_image_enabled) {
			device_features.sparseBinding          = VK_TRUE;
			device_features.sparseResidencyImage2D = VK_TRUE;
		}
	}
	// Native FP64 arithmetic (upstream 16b83a034) declares SignedZeroInfNanPreserve for 64-bit
	// floats; 32-bit rounding stays native, like ordinary FP32 arithmetic (upstream 7992aecb7).
	device_features.shaderFloat64 =
	    supported_features2.features.shaderFloat64 &&
	    properties12.shaderSignedZeroInfNanPreserveFloat64;

	vk::PhysicalDeviceRobustness2FeaturesEXT robustness2 {};
#if defined(__APPLE__)
	robustness2.pNext = &features12;
#else
	vk::PhysicalDeviceFragmentShaderBarycentricFeaturesKHR fragment_barycentric {};
	fragment_barycentric.pNext                     = &features12;
	fragment_barycentric.fragmentShaderBarycentric = VK_TRUE;
	void* const barycentric_chain =
	    barycentric_supported ? static_cast<void*>(&fragment_barycentric) : static_cast<void*>(&features12);
	robustness2.pNext = barycentric_chain;
#endif
	if (robustness2_ext_enabled) {
		robustness2.robustBufferAccess2 = supported_robustness2.robustBufferAccess2;
		robustness2.robustImageAccess2  = supported_robustness2.robustImageAccess2;
		robustness2.nullDescriptor      = supported_robustness2.nullDescriptor;
	}

	auto features13 = WindowContext::RequiredVulkan13Features();
#if defined(__APPLE__)
	features13.pNext = robustness2_ext_enabled ? static_cast<void*>(&robustness2)
	                                           : static_cast<void*>(&features12);
#else
	features13.pNext = robustness2_ext_enabled ? static_cast<void*>(&robustness2) : barycentric_chain;
#endif
	features13.robustImageAccess   = supported_features13.robustImageAccess;
	features13.subgroupSizeControl = graphics.subgroup_size_control_enabled ? VK_TRUE : VK_FALSE;
	features13.pipelineCreationCacheControl =
	    graphics.pipeline_creation_cache_control_enabled ? VK_TRUE : VK_FALSE;

	LOGF("Vulkan robustness: robustImageAccess=%s robustImageAccess2=%s\n",
	     features13.robustImageAccess == VK_TRUE ? "true" : "false",
	     robustness2_ext_enabled && robustness2.robustImageAccess2 == VK_TRUE ? "true" : "false");

	vk::DeviceCreateInfo create_info {};
	vk::PhysicalDeviceMeshShaderFeaturesEXT mesh_features {};
	mesh_features.pNext                 = &features13;
	mesh_features.meshShader            = graphics.mesh_shader_enabled;
	mesh_features.taskShader            = graphics.mesh_shader_enabled;
	feedback_dynamic.pNext =
	    mesh_extension ? static_cast<void*>(&mesh_features) : static_cast<void*>(&features13);
	create_info.pNext = graphics.attachment_feedback_loop_enabled
	                        ? static_cast<void*>(&feedback_layout)
	                        : feedback_dynamic.pNext;
	if (graphics.provoking_vertex_last_enabled) {
		provoking_vertex.pNext = const_cast<void*>(create_info.pNext);
		provoking_vertex.transformFeedbackPreservesProvokingVertex = VK_FALSE;
		create_info.pNext = &provoking_vertex;
	}
	features12.drawIndirectCount = graphics.draw_indirect_count_enabled ? VK_TRUE : VK_FALSE;
	features12.samplerFilterMinmax = graphics.sampler_filter_minmax_enabled ? VK_TRUE : VK_FALSE;
	features12.uniformBufferStandardLayout = supported_features12.uniformBufferStandardLayout;
	features12.shaderStorageBufferArrayNonUniformIndexing =
	    graphics.storage_buffer_array_non_uniform_indexing_enabled ? VK_TRUE : VK_FALSE;
	vk::PhysicalDeviceIndexTypeUint8FeaturesKHR index_type_uint8 {};
	if (graphics.index_type_uint8_enabled) {
		index_type_uint8.indexTypeUint8 = VK_TRUE;
		index_type_uint8.pNext          = const_cast<void*>(create_info.pNext);
		create_info.pNext               = &index_type_uint8;
	}
	vk::DeviceDiagnosticsConfigCreateInfoNV diagnostics_config {};
	vk::PhysicalDeviceDiagnosticsConfigFeaturesNV diagnostics_features {};
	if (HasExtension(device_extensions, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME)) {
		vk::PhysicalDeviceDiagnosticsConfigFeaturesNV supported_diagnostics {};
		vk::PhysicalDeviceFeatures2                   diagnostics_query {};
		diagnostics_query.pNext = &supported_diagnostics;
		physical_device.getFeatures2(&diagnostics_query);
		if (supported_diagnostics.diagnosticsConfig) {
			diagnostics_config.flags =
			    vk::DeviceDiagnosticsConfigFlagBitsNV::eEnableShaderDebugInfo |
			    vk::DeviceDiagnosticsConfigFlagBitsNV::eEnableResourceTracking |
			    vk::DeviceDiagnosticsConfigFlagBitsNV::eEnableShaderErrorReporting;
			diagnostics_config.pNext = const_cast<void*>(create_info.pNext);
			diagnostics_features.diagnosticsConfig = VK_TRUE;
			diagnostics_features.pNext = &diagnostics_config;
			create_info.pNext = &diagnostics_features;
		}
	}
	// KYTY_EQAA_MIXED with NV mixed samples: TRUNCATE coverage reduction (CreateVulkan added the
	// extension only when the device has the feature).
	vk::PhysicalDeviceCoverageReductionModeFeaturesNV coverage_reduction {};
	if (HasExtension(device_extensions, VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME)) {
		coverage_reduction.coverageReductionMode = VK_TRUE;
		coverage_reduction.pNext                 = const_cast<void*>(create_info.pNext);
		create_info.pNext                        = &coverage_reduction;
	}
	vk::PhysicalDeviceAddressBindingReportFeaturesEXT address_binding {};
	if (HasExtension(device_extensions, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME)) {
		address_binding.reportAddressBinding = VK_TRUE;
		address_binding.pNext                = const_cast<void*>(create_info.pNext);
		create_info.pNext                    = &address_binding;
	}
	vk::PhysicalDeviceFaultFeaturesEXT device_fault {};
	if (HasExtension(device_extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
		vk::PhysicalDeviceFaultFeaturesEXT supported_fault {};
		vk::PhysicalDeviceFeatures2        fault_query {};
		fault_query.pNext = &supported_fault;
		physical_device.getFeatures2(&fault_query);
		if (supported_fault.deviceFault) {
			device_fault.deviceFault      = VK_TRUE;
			device_fault.deviceFaultVendorBinary = supported_fault.deviceFaultVendorBinary;
			device_fault.pNext            = const_cast<void*>(create_info.pNext);
			create_info.pNext             = &device_fault;
			graphics.device_fault_enabled = true;
		}
	}
	// KYTY_GPU_BREADCRUMBS: device-uncached marker memory (gpuBreadcrumbs.cpp).
	vk::PhysicalDeviceCoherentMemoryFeaturesAMD coherent_memory {};
	if (HasExtension(device_extensions, VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME)) {
		vk::PhysicalDeviceCoherentMemoryFeaturesAMD supported_coherent {};
		vk::PhysicalDeviceFeatures2                 coherent_query {};
		coherent_query.pNext = &supported_coherent;
		physical_device.getFeatures2(&coherent_query);
		if (supported_coherent.deviceCoherentMemory) {
			coherent_memory.deviceCoherentMemory  = VK_TRUE;
			coherent_memory.pNext                 = const_cast<void*>(create_info.pNext);
			create_info.pNext                     = &coherent_memory;
			graphics.device_coherent_memory_enabled = true;
		}
	}
	vk::PhysicalDeviceMaintenance8FeaturesKHR maintenance8 {};
	if (graphics.maintenance8_enabled) {
		maintenance8.maintenance8 = VK_TRUE;
		maintenance8.pNext        = const_cast<void*>(create_info.pNext);
		create_info.pNext         = &maintenance8;
	}
	// KYTY_PIPELINE_STATS: pipelineExecutableInfo (the extension was added only when requested).
	vk::PhysicalDevicePipelineExecutablePropertiesFeaturesKHR executable_info {};
	if (HasExtension(device_extensions, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
		executable_info.pipelineExecutableInfo = VK_TRUE;
		executable_info.pNext                  = const_cast<void*>(create_info.pNext);
		create_info.pNext                      = &executable_info;
		PipelineStats::SetEnabled(true);
	}
	vk::PhysicalDeviceGraphicsPipelineLibraryFeaturesEXT pipeline_library {};
	if (graphics.pipeline_library_enabled) {
		pipeline_library.graphicsPipelineLibrary = VK_TRUE;
		pipeline_library.pNext                   = const_cast<void*>(create_info.pNext);
		create_info.pNext                        = &pipeline_library;
	}
	if (shader_clock.shaderDeviceClock == VK_TRUE || shader_clock.shaderSubgroupClock == VK_TRUE) {
		shader_clock.pNext = const_cast<void*>(create_info.pNext);
		create_info.pNext  = &shader_clock;
	}
	if (compute_derivatives.computeDerivativeGroupQuads == VK_TRUE) {
		compute_derivatives.pNext = const_cast<void*>(create_info.pNext);
		create_info.pNext         = &compute_derivatives;
	}
	if (fragment_interlock.fragmentShaderPixelInterlock == VK_TRUE) {
		fragment_interlock.pNext = const_cast<void*>(create_info.pNext);
		create_info.pNext        = &fragment_interlock;
	}
	if (graphics.shader_image_int64_atomics_enabled) {
		image_atomic_int64.pNext = const_cast<void*>(create_info.pNext);
		image_atomic_int64.sparseImageInt64Atomics = VK_FALSE;
		create_info.pNext = &image_atomic_int64;
	}
	if (graphics.conditional_rendering_enabled) {
		conditional_rendering.pNext = const_cast<void*>(create_info.pNext);
		create_info.pNext = &conditional_rendering;
	}
	// The renderer only uses the Vulkan 1.3 core dynamic states, but RADV (Mesa 26.3) creates its
	// PS epilog cache only when this EXT feature is enabled and crashes in vkCmdDraw when a
	// depth- or stencil-writing fragment shader needs an epilog (upstream 597137e8b).
	vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT extended_dynamic_state {};
	extended_dynamic_state.extendedDynamicState = VK_TRUE;
	if (HasExtension(device_extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
		extended_dynamic_state.pNext = const_cast<void*>(create_info.pNext);
		create_info.pNext = &extended_dynamic_state;
	}
	// KYTY_RT_HW: host ray queries over acceleration structures that mirror the guest BVHs
	// (NativeRayTracing). Without the features the switch is cleared before any shader compiles.
	vk::PhysicalDeviceAccelerationStructureFeaturesKHR acceleration_structure {};
	vk::PhysicalDeviceRayQueryFeaturesKHR              ray_query {};
	if (HasExtension(device_extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
	    HasExtension(device_extensions, VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
		vk::PhysicalDeviceAccelerationStructureFeaturesKHR supported_acceleration {};
		vk::PhysicalDeviceRayQueryFeaturesKHR              supported_query {};
		supported_acceleration.pNext = &supported_query;
		vk::PhysicalDeviceFeatures2 rt_query {};
		rt_query.pNext = &supported_acceleration;
		physical_device.getFeatures2(&rt_query);
		if (supported_acceleration.accelerationStructure && supported_query.rayQuery) {
			acceleration_structure.accelerationStructure = VK_TRUE;
			ray_query.rayQuery                           = VK_TRUE;
			acceleration_structure.pNext                 = &ray_query;
			ray_query.pNext                              = const_cast<void*>(create_info.pNext);
			create_info.pNext                            = &acceleration_structure;
			graphics.native_ray_tracing_enabled          = true;
		}
	}
	if (ShaderRecompiler::GetCodegenOptions().rt_hw && !graphics.native_ray_tracing_enabled) {
		auto options  = ShaderRecompiler::GetCodegenOptions();
		options.rt_hw = options.rt_hw_verify = false;
		ShaderRecompiler::SetCodegenOptions(options);
	}
	LOGF("Vulkan native ray tracing (KYTY_RT_HW): %s\n", graphics.native_ray_tracing_enabled ? "enabled" : "off");
	// --relaxed-shader-float (upstream 8dbee8635) = KYTY_RELAXED_FLOAT=1 (CodegenOptions::relaxed_float).
	if (Config::RelaxedShaderFloatEnabled() && !ShaderRecompiler::GetCodegenOptions().relaxed_float) {
		auto options          = ShaderRecompiler::GetCodegenOptions();
		options.relaxed_float = true;
		ShaderRecompiler::SetCodegenOptions(options);
	}
	create_info.pQueueCreateInfos       = queue_create_infos.data();
	create_info.queueCreateInfoCount    = queue_create_count;
	create_info.enabledExtensionCount   = static_cast<uint32_t>(device_extensions.size());
	create_info.ppEnabledExtensionNames = device_extensions.data();
	create_info.pEnabledFeatures        = &device_features;

	vk::Device device = nullptr;

	auto result = physical_device.createDevice(&create_info, nullptr, &device);
	if (result != vk::Result::eSuccess && device_extensions.size() > base_extension_count) {
		std::string extra;
		for (size_t i = base_extension_count; i < device_extensions.size(); ++i) {
			extra += std::string(" ") + device_extensions[i];
		}
		Log::WriteToConsoleAndLog(fmt::format(
		    "DLSS: vkCreateDevice failed ({}), retrying without NGX extensions:{}\n",
		    vk::to_string(result), extra));
		device_extensions.resize(base_extension_count);
		create_info.enabledExtensionCount = static_cast<uint32_t>(base_extension_count);
		create_info.ppEnabledExtensionNames = device_extensions.data();
		Dlss::Shutdown();
		device = nullptr;
		result = physical_device.createDevice(&create_info, nullptr, &device);
		Log::WriteToConsoleAndLog(fmt::format("Vulkan: device retry with linear PSSR: {}\n",
		                                      vk::to_string(result)));
	}
	if (result != vk::Result::eSuccess) {
		Log::WriteToConsoleAndLog(fmt::format("vkCreateDevice failed: {} ({})\n",
		                                      vk::to_string(result), static_cast<int>(result)));
		if (graphics.native_ray_tracing_enabled) {
			// KYTY_RT_HW diagnostics: the extensions and feature structures of the failed device,
			// and which other extension, left out, lets a device with ray tracing be created.
			std::string text;
			for (const auto* name: device_extensions) {
				text += std::string(name) + " ";
			}
			LOGF("vkCreateDevice extensions: %s\n", text.c_str());
			text.clear();
			for (const auto* next = static_cast<const vk::BaseInStructure*>(create_info.pNext); next != nullptr;
			     next = next->pNext) {
				text += vk::to_string(next->sType) + " ";
			}
			LOGF("vkCreateDevice features: %s\n", text.c_str());
			for (size_t skip = 0; skip < device_extensions.size(); skip++) {
				const std::string_view name = device_extensions[skip];
				if (name == VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME || name == VK_KHR_RAY_QUERY_EXTENSION_NAME ||
				    name == VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) {
					continue;
				}
				auto extensions = device_extensions;
				extensions.erase(extensions.begin() + static_cast<ptrdiff_t>(skip));
				auto probe_info                    = create_info;
				probe_info.enabledExtensionCount   = static_cast<uint32_t>(extensions.size());
				probe_info.ppEnabledExtensionNames = extensions.data();
				vk::Device probe = nullptr;
				if (physical_device.createDevice(&probe_info, nullptr, &probe) == vk::Result::eSuccess) {
					LOGF("vkCreateDevice with ray tracing succeeds without %s\n", device_extensions[skip]);
					probe.destroy();
				}
			}
			// The same with one feature structure left out of the chain at a time.
			auto* head = reinterpret_cast<vk::BaseOutStructure*>(const_cast<void*>(create_info.pNext));
			for (vk::BaseOutStructure *previous = nullptr, *current = head; current != nullptr;
			     previous = current, current = current->pNext) {
				auto probe_info = create_info;
				if (previous == nullptr) {
					probe_info.pNext = current->pNext;
				} else {
					previous->pNext = current->pNext;
				}
				vk::Device probe = nullptr;
				const auto probe_result = physical_device.createDevice(&probe_info, nullptr, &probe);
				if (previous != nullptr) {
					previous->pNext = current;
				}
				if (probe_result == vk::Result::eSuccess) {
					LOGF("vkCreateDevice with ray tracing succeeds without %s\n", vk::to_string(current->sType).c_str());
					probe.destroy();
				}
			}
			// And with the core feature structures only (Vulkan 1.1-1.3 and ray tracing).
			{
				std::vector<vk::BaseOutStructure*> kept;
				for (auto* current = head; current != nullptr; current = current->pNext) {
					if (current->sType == vk::StructureType::ePhysicalDeviceVulkan11Features ||
					    current->sType == vk::StructureType::ePhysicalDeviceVulkan12Features ||
					    current->sType == vk::StructureType::ePhysicalDeviceVulkan13Features ||
					    current->sType == vk::StructureType::ePhysicalDeviceAccelerationStructureFeaturesKHR ||
					    current->sType == vk::StructureType::ePhysicalDeviceRayQueryFeaturesKHR) {
						kept.push_back(current);
					}
				}
				std::vector<vk::BaseOutStructure*> nodes;
				for (auto* current = head; current != nullptr; current = current->pNext) {
					nodes.push_back(current);
				}
				for (size_t i = 0; i < kept.size(); i++) {
					kept[i]->pNext = i + 1 < kept.size() ? kept[i + 1] : nullptr;
				}
				auto probe_info  = create_info;
				probe_info.pNext = kept.empty() ? nullptr : kept.front();
				const std::vector<const char*> core {VK_KHR_SWAPCHAIN_EXTENSION_NAME,
				                                     VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
				                                     VK_KHR_RAY_QUERY_EXTENSION_NAME,
				                                     VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME};
				probe_info.enabledExtensionCount   = static_cast<uint32_t>(core.size());
				probe_info.ppEnabledExtensionNames = core.data();
				vk::Device probe = nullptr;
				const auto probe_result = physical_device.createDevice(&probe_info, nullptr, &probe);
				LOGF("vkCreateDevice with ray tracing, core features and extensions only: %s\n",
				     vk::to_string(probe_result).c_str());
				if (probe_result == vk::Result::eSuccess) {
					probe.destroy();
				}
				probe_info.pEnabledFeatures = nullptr;
				const auto bare = physical_device.createDevice(&probe_info, nullptr, &probe);
				LOGF("... and without VkPhysicalDeviceFeatures: %s\n", vk::to_string(bare).c_str());
				if (bare == vk::Result::eSuccess) {
					probe.destroy();
				}
				for (size_t i = 0; i < nodes.size(); i++) {
					nodes[i]->pNext = i + 1 < nodes.size() ? nodes[i + 1] : nullptr;
				}
			}
		}
		return nullptr;
	}

	if (DeviceFaultDiagnosticsEnabled()) {
		std::printf("Device-fault diagnostics: EXT fault=%u vendor binary=%u NV checkpoints=%u NV tracking/debug=%u\n",
		            static_cast<unsigned>(device_fault.deviceFault),
		            static_cast<unsigned>(device_fault.deviceFaultVendorBinary),
		            graphics.diagnostic_checkpoints_enabled ? 1u : 0u,
		            static_cast<unsigned>(diagnostics_features.diagnosticsConfig));
		std::fflush(stdout);
	}
	return device;
}

// KYTY_DEVICE_FAULT_DIAGNOSTICS=1: the device facts that decide AMD/NVIDIA code paths, on the
// console (players send console text, not the log file): driver, queues, memory heaps (a
// host-visible VRAM heap of 2 GiB or more is resizable BAR / Smart Access Memory), subgroups.
static void PrintDeviceReport(const GraphicContext& graphics) {
	const auto&                          physical = graphics.physical_device;
	vk::PhysicalDeviceDriverProperties   driver {};
	vk::PhysicalDeviceProperties2        properties {};
	properties.pNext = &driver;
	physical.getProperties2(&properties);
	const auto& p = properties.properties;
	std::printf("Device report: %s, vendor 0x%04x device 0x%04x, driver %s (%s), driver version 0x%08x, "
	            "Vulkan %u.%u.%u, timestamp period %.3f ns\n",
	            p.deviceName.data(), p.vendorID, p.deviceID, driver.driverName.data(),
	            driver.driverInfo.data(), p.driverVersion, VK_VERSION_MAJOR(p.apiVersion),
	            VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
	            static_cast<double>(p.limits.timestampPeriod));
	uint32_t family_count = 0;
	physical.getQueueFamilyProperties(&family_count, nullptr);
	std::vector<vk::QueueFamilyProperties> families(family_count);
	physical.getQueueFamilyProperties(&family_count, families.data());
	for (uint32_t i = 0; i < family_count; i++) {
		std::printf("Device report: queue family %u: %u queue(s), flags 0x%x, timestamp bits %u%s%s\n", i,
		            families[i].queueCount,
		            static_cast<uint32_t>(static_cast<VkQueueFlags>(families[i].queueFlags)),
		            families[i].timestampValidBits, i == graphics.queue_family ? " (graphics)" : "",
		            i == graphics.transfer_queue_family ? " (upload DMA)" : "");
	}
	const auto& memory = graphics.GetPhysicalDeviceMemoryProperties();
	for (uint32_t h = 0; h < memory.memoryHeapCount; h++) {
		std::string types;
		for (uint32_t t = 0; t < memory.memoryTypeCount; t++) {
			if (memory.memoryTypes[t].heapIndex == h) {
				types += fmt::format(" {}:0x{:x}", t,
				                     static_cast<uint32_t>(static_cast<VkMemoryPropertyFlags>(
				                         memory.memoryTypes[t].propertyFlags)));
			}
		}
		std::printf("Device report: heap %u: %.0f MiB, flags 0x%x, types%s\n", h,
		            static_cast<double>(memory.memoryHeaps[h].size) / (1024.0 * 1024.0),
		            static_cast<uint32_t>(static_cast<VkMemoryHeapFlags>(memory.memoryHeaps[h].flags)),
		            types.c_str());
	}
	std::printf("Device report: subgroups default %u, min %u, max %u, required-size stages 0x%x, compute "
	            "wave64 %s%s; side queue %s; sparse buffer %s, sparse image %s; depth feedback loop %s; mesh "
	            "shaders %s; device-coherent memory %s\n",
	            graphics.subgroup_size, graphics.min_subgroup_size, graphics.max_subgroup_size,
	            static_cast<uint32_t>(static_cast<VkShaderStageFlags>(graphics.required_subgroup_size_stages)),
	            graphics.SupportsComputeWave64() ? "native" : "two lanes per invocation",
	            graphics.compute_wave64_split ? " (KYTY_COMPUTE_WAVE64=0)" : "",
	            graphics.side_queue_index != 0 ? "queue 1" : "shared",
	            graphics.sparse_residency_buffer_enabled ? "on" : "off",
	            graphics.sparse_residency_image_enabled ? "on" : "off",
	            graphics.attachment_feedback_loop_enabled ? "yes" : "no (GENERAL layout)",
	            graphics.mesh_shader_enabled ? "yes" : "no",
	            graphics.device_coherent_memory_enabled ? "enabled" : "off");
	{
		namespace Recompiler = ShaderRecompiler;
		const auto mode      = Recompiler::GetCodegenOptions().wave32_clusters;
		const auto clusters  = Recompiler::Spirv::GetHostWaveClusters();
		const auto stage     = [mode](bool host) {
			return mode == Recompiler::Wave32Clusters::Force ? "on (forced)"
			       : mode == Recompiler::Wave32Clusters::Off ? (host ? "OFF (needed)" : "off")
			       : host                                    ? "on"
			                                                 : "not needed";
		};
		std::printf("Device report: wave32 clusters (KYTY_WAVE32_CLUSTERS): vertex %s, pixel %s, mesh %s\n",
		            stage(clusters.vertex), stage(clusters.pixel), stage(clusters.mesh));
	}
	std::fflush(stdout);
}

// One line on the console and in the printf file (_kyty.txt), so a player's log answers "which
// settings?" for the stability switches, with their effective values (after defaults and auto).
static void LogStabilitySwitches(const GraphicContext& graphics) {
	const auto defer = PageManager::DeferProtectsMode(); // bits: 1 on, 2 all, 4 verify
	const char* defer_text = defer == 0   ? "0"
	                         : defer == 3 ? "all"
	                         : defer == 5 ? "verify"
	                         : defer == 7 ? "verify-all"
	                                      : "1";
	const auto  eop      = EopTimestamps::GetMode();
	const char* eop_text = eop == EopTimestamps::Mode::Gpu         ? "gpu"
	                       : eop == EopTimestamps::Mode::GpuVerify ? "gpu-verify"
	                       : eop == EopTimestamps::Mode::Busy      ? "busy"
	                                                               : "record";
	const auto  targets      = DrawRun::Detail::g_targets.Get();
	const char* targets_text = targets == 0 ? "0" : targets == 2 ? "verify" : targets == 3 ? "exit" : "1";
	const auto  vcache       = Common::GetVCacheMode();
	const char* vcache_text  = vcache == Common::VCacheMode::Auto ? "auto"
	                           : vcache == Common::VCacheMode::On ? "1"
	                                                              : "0";
	const auto sparse_mode =
	    Common::TextureSparseResidency::Parse(std::getenv("KYTY_TEXTURE_SPARSE_RESIDENCY"));
	Log::WriteToConsoleAndLog(fmt::format(
	    "Kyty stability switches: KYTY_DEFER_PROTECTS={} KYTY_TEXTURE_SPARSE_RESIDENCY={} "
	    "KYTY_DEVICE_FAULT_DIAGNOSTICS={} KYTY_EOP_TIMESTAMPS={} KYTY_DRAW_RUN_RECALL={} "
	    "KYTY_DRAW_RUN_TARGETS={} KYTY_DRAW_RUN_PIPESWAP={} KYTY_VCACHE_PLACEMENT={}\n",
	    defer_text,
	    Common::TextureSparseResidency::ResolvedName(sparse_mode,
	                                                 graphics.sparse_residency_image_enabled),
	    DeviceFaultDiagnosticsEnabled() ? 1 : 0, eop_text, DrawRun::RecallEnabled() ? 1 : 0,
	    targets_text, DrawRun::PipeSwapEnabled() ? 1 : 0, vcache_text));
}

#if defined(_WIN32)
// KYTY_FULLSCREEN_EXCLUSIVE=0|1 (default unset; chenxiao07/KytyPS5 507d5b6e5): exclusive
// fullscreen disallowed (0) or allowed (1) through VK_EXT_full_screen_exclusive; unset leaves the
// choice to the driver, as before. On an RX 9060 XT fullscreen ran ~8-10% slower than a window
// while AMD's driver took its own exclusive path; =0 made it as fast as the window.
static int FullscreenExclusiveRequest() {
	static const int request = [] {
		const char* value = std::getenv("KYTY_FULLSCREEN_EXCLUSIVE");
		return value == nullptr || *value == '\0' ? -1 : value[0] == '0' ? 0 : 1;
	}();
	return request;
}
#endif

static void VulkanGetExtensions(VulkanExtensions& r) {
	uint32_t required_extensions_count = 0;

	const char* const* extensions = SDL_Vulkan_GetInstanceExtensions(&required_extensions_count);
	EXIT_NOT_IMPLEMENTED(extensions == nullptr);
	EXIT_NOT_IMPLEMENTED(required_extensions_count == 0);
	r.required_extensions.assign(extensions, extensions + required_extensions_count);

	r.available_extensions =
	    EnumerateVulkan<vk::ExtensionProperties>( // @suppress("Ambiguous problem")
	        "vkEnumerateInstanceExtensionProperties",
	        [](uint32_t* count, vk::ExtensionProperties* values) {
		        return vk::enumerateInstanceExtensionProperties(nullptr, count, values);
	        });

	r.enable_validation_layers = Config::VulkanValidationEnabled();
	if (Config::HdrEnabled() &&
	    HasExtension(r.available_extensions, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) &&
	    !HasExtension(r.required_extensions, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
		r.required_extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
	}

#if defined(_WIN32)
	// KYTY_FULLSCREEN_EXCLUSIVE: VK_EXT_full_screen_exclusive needs this instance extension.
	if (FullscreenExclusiveRequest() >= 0 &&
	    HasExtension(r.available_extensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
	    !HasExtension(r.required_extensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
		r.required_extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
	}
#endif

	if (HasExtension(r.available_extensions, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
		r.required_extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	} else {
		r.enable_validation_layers = false;
	}

	for (const char* ext: r.required_extensions) {
		LOGF("Vulkan required extension: %s\n", ext);
	}

	for (const auto& ext: r.available_extensions) {
		LOGF("Vulkan available extension: %s, version = %u\n", ext.extensionName.data(),
		     ext.specVersion);
	}

	r.available_layers = EnumerateVulkan<vk::LayerProperties>( // @suppress("Ambiguous problem")
	    "vkEnumerateInstanceLayerProperties", [](uint32_t* count, vk::LayerProperties* values) {
		    return vk::enumerateInstanceLayerProperties(count, values);
	    });

	for (const auto& l: r.available_layers) {
		LOGF("Vulkan available layer: %s, specVersion = %u, implVersion = %u, %s\n",
		     l.layerName.data(), l.specVersion, l.implementationVersion, l.description.data());
	}

	r.required_layers = {"VK_LAYER_KHRONOS_validation"};

	if (r.enable_validation_layers) {
		for (const char* l: r.required_layers) {
			if (!HasLayer(r.available_layers, l)) {
				LOGF("no validation layer: %s\n", l);
				r.enable_validation_layers = false;
				break;
			}
		}
	}

	if (r.enable_validation_layers) {
		auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
		    "vkEnumerateInstanceExtensionProperties",
		    [](uint32_t* count, vk::ExtensionProperties* values) {
			    return vk::enumerateInstanceExtensionProperties("VK_LAYER_KHRONOS_validation",
			                                                    count, values);
		    });

		for (const auto& ext: available_extensions) {
			LOGF("VK_LAYER_KHRONOS_validation available extension: %s, version = %u\n",
			     ext.extensionName.data(), ext.specVersion);
		}

		if (HasExtension(available_extensions, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME)) {
			r.required_extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
		} else {
			r.enable_validation_layers = false;
		}
	}
}

// Validation errors and warnings are recorded in a file (KYTY_VULKAN_VALIDATION_LOG, default
// _kyty_vulkan_validation.log) and the game keeps running: users turn the launcher's validation
// option on while troubleshooting, and a known message would otherwise stop every game at boot.
// KYTY_VULKAN_VALIDATION_MODE=exit restores exiting on the first validation error. Each message
// id is written in full for its first five occurrences, then as a count at every power of two.
static bool VulkanValidationLogOnly() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_VULKAN_VALIDATION_MODE");
		return value == nullptr || std::strcmp(value, "exit") != 0;
	}();
	return enabled;
}

static void RecordVulkanValidationMessage(const char*                                   severity,
                                          const vk::DebugUtilsMessengerCallbackDataEXT* data) {
	static std::mutex                                mutex;
	static std::unordered_map<std::string, uint64_t> counts;
	static std::FILE*                                file = [] {
		const char* path = std::getenv("KYTY_VULKAN_VALIDATION_LOG");
		return std::fopen(path != nullptr && path[0] != 0 ? path : "_kyty_vulkan_validation.log",
		                  "a");
	}();
	// Key on the message id plus its first line with handles and numbers blanked, so the same id
	// raised by different commands (e.g. two unrelated hazards) is reported separately.
	std::string first_line(data->pMessage, std::strcspn(data->pMessage, "\r\n"));
	std::string shape;
	shape.reserve(first_line.size());
	for (size_t i = 0; i < first_line.size(); i++) {
		const char c = first_line[i];
		if (c >= '0' && c <= '9') {
			if (shape.empty() || shape.back() != '#') {
				shape.push_back('#');
			}
			if (c == '0' && i + 1 < first_line.size() && (first_line[i + 1] == 'x')) {
				i++;
			}
			while (i + 1 < first_line.size() &&
			       std::isxdigit(static_cast<unsigned char>(first_line[i + 1])) != 0) {
				i++;
			}
			continue;
		}
		shape.push_back(c);
	}
	const std::string id = std::string(severity) + " " +
	                       (data->pMessageIdName != nullptr ? data->pMessageIdName : "?") + " | " +
	                       shape.substr(0, 160);
	std::scoped_lock lock(mutex);
	if (counts.size() >= 4096 && counts.find(id) == counts.end()) {
		return;
	}
	const auto count = ++counts[id];
	if (file == nullptr) {
		return;
	}
	if (count <= 5) {
		std::fprintf(file, "[%s] occurrence %llu\n%s\n\n", id.c_str(),
		             static_cast<unsigned long long>(count), data->pMessage);
	} else if ((count & (count - 1)) == 0) {
		std::fprintf(file, "[%s] repeated %llu times\n", id.c_str(),
		             static_cast<unsigned long long>(count));
	}
	std::fflush(file);
}

static VKAPI_ATTR vk::Bool32 VKAPI_CALL VulkanDebugMessengerCallback(
    vk::DebugUtilsMessageSeverityFlagBitsEXT      message_severity,
    vk::DebugUtilsMessageTypeFlagsEXT             message_types,
    const vk::DebugUtilsMessengerCallbackDataEXT* callback_data, void* /*user_data*/) {
	EXIT_IF(callback_data == nullptr);
	EXIT_IF(callback_data->pMessage == nullptr);

	if (VulkanValidationLogOnly() &&
	    (message_severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eError ||
	     message_severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning)) {
		static std::once_flag announce;
		std::call_once(announce, [] {
			LOGF("Vulkan validation: errors and warnings are written to the validation log file and "
			     "do not stop the game (KYTY_VULKAN_VALIDATION_MODE=exit stops at the first error); "
			     "validation makes the game much slower\n");
		});
		RecordVulkanValidationMessage(
		    message_severity == vk::DebugUtilsMessageSeverityFlagBitsEXT::eError ? "E" : "W",
		    callback_data);
		return VK_FALSE;
	}

	const char*     severity_str   = nullptr;
	fmt::text_style severity_style = Log::Color::Default;
	bool            skip           = false;
	bool            error          = false;
	bool            debug_printf   = false;
	switch (message_severity) {
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose:
			severity_str   = "V";
			severity_style = Log::Color::BrightWhite;
			skip           = true;
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo:
			if ((message_types & vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation) &&
			    Config::SpirvDebugPrintfEnabled() && callback_data->pMessageIdName != nullptr &&
			    strcmp(callback_data->pMessageIdName, "UNASSIGNED-DEBUG-PRINTF") == 0) {
				debug_printf   = true;
				severity_style = Log::Color::BrightYellow;
				skip           = true;
			} else {
				severity_str   = "I";
				severity_style = Log::Color::Default;
				skip           = true;
			}
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning:
			severity_str   = "W";
			severity_style = Log::Color::Red;
			break;
		case vk::DebugUtilsMessageSeverityFlagBitsEXT::eError:
			severity_str   = "E";
			severity_style = Log::Color::BrightRed;
			// Only validation errors are fatal; GENERAL-type errors can come
			// from unrelated loader/layer issues (e.g. a broken overlay).
			error = static_cast<bool>(message_types &
			                          vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation);
			break;
		default: severity_str = "?";
	}

	if (error) {
		EXIT("[Vulkan][%s][%u]: %s\n", severity_str, static_cast<uint32_t>(message_types),
		     callback_data->pMessage);
	}

	if (!skip) {
		LOGF_COLOR(severity_style, "[Vulkan][%s][%u]: %s\n", severity_str,
		           static_cast<uint32_t>(message_types), callback_data->pMessage);
	}

	if (debug_printf) {
		auto strs = Common::Split(std::string(callback_data->pMessage), '|');
		if (!strs.empty()) {
			LOGF_COLOR(severity_style, "%s\n", strs[strs.size() - 1].c_str());
		}
	}

	return VK_FALSE;
}

static VKAPI_ATTR vk::Result VKAPI_CALL VulkanCreateDebugUtilsMessengerEXT(
    vk::Instance instance, const vk::DebugUtilsMessengerCreateInfoEXT* create_info,
    const vk::AllocationCallbacks* allocator, vk::DebugUtilsMessengerEXT* messenger) {
	EXIT_IF(instance == nullptr);

	if (auto func = VULKAN_HPP_DEFAULT_DISPATCHER.vkCreateDebugUtilsMessengerEXT; func != nullptr) {
		return instance.createDebugUtilsMessengerEXT(create_info, allocator, messenger);
	}
	return vk::Result::eErrorExtensionNotPresent;
}

static void VulkanCheckInstanceVersion() {
	uint32_t version = VK_API_VERSION_1_0;

	if (VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateInstanceVersion != nullptr) {
		auto result = vk::enumerateInstanceVersion(&version);
		if (result != vk::Result::eSuccess) {
			EXIT("Could not query Vulkan loader version: %s\n", vk::to_string(result).c_str());
		}
	}

	LOGF("Vulkan loader version: %u.%u.%u\n", VK_VERSION_MAJOR(version), VK_VERSION_MINOR(version),
	     VK_VERSION_PATCH(version));
	if (version < VULKAN_TARGET_API_VERSION) {
		EXIT("Vulkan %u.%u is required, but loader supports only %u.%u.%u\n",
		     VK_VERSION_MAJOR(VULKAN_TARGET_API_VERSION),
		     VK_VERSION_MINOR(VULKAN_TARGET_API_VERSION), VK_VERSION_MAJOR(version),
		     VK_VERSION_MINOR(version), VK_VERSION_PATCH(version));
	}
}

void WindowContext::CreateVulkan() {
	EXIT_IF(window == nullptr);
	EXIT_IF(graphic_ctx.instance != nullptr);
	EXIT_IF(graphic_ctx.physical_device != nullptr);
	EXIT_IF(graphic_ctx.device != nullptr);
	EXIT_IF(surface != nullptr);

	auto get_instance_proc_addr =
	    reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
	if (get_instance_proc_addr == nullptr) {
		EXIT("Could not load Vulkan: %s\n", SDL_GetError());
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(get_instance_proc_addr);

	Vr::OpenXrInit();
	// Only a Pro-enabled title can submit temporal libPsml requests.
	if (Loader::SystemContentIsTrinityMode()) {
		Dlss::Load();
	}

	VulkanExtensions r;
	VulkanGetExtensions(r);
	Vr::OpenXrAppendExtensions(r.required_extensions, r.available_extensions, false);
	VulkanCheckInstanceVersion();

	vk::ApplicationInfo app_info {};
	app_info.pApplicationName   = "Kyty";
	app_info.applicationVersion = 1;
	app_info.pEngineName        = "Kyty";
	app_info.engineVersion      = 1;
	app_info.apiVersion         = VULKAN_TARGET_API_VERSION; // NOLINT

	if (Config::SpirvDebugPrintfEnabled() && Config::GpuAssistedValidationEnabled()) {
		EXIT("--spirv-debug-printf and --gpu-assisted-validation are mutually exclusive\n");
	}

	vk::ValidationFeatureEnableEXT enabled_features[4]    = {};
	uint32_t                       enabled_features_count = 0;
	// KYTY_VULKAN_SYNC_VALIDATION=1: synchronization validation (missing or wrong barriers).
	if (const char* sync = std::getenv("KYTY_VULKAN_SYNC_VALIDATION"); sync != nullptr && sync[0] == '1') {
		enabled_features[enabled_features_count++] =
		    vk::ValidationFeatureEnableEXT::eSynchronizationValidation;
	}
#ifdef KYTY_ENABLE_BEST_PRACTICES
	enabled_features[enabled_features_count++] = vk::ValidationFeatureEnableEXT::eBestPractices;
#endif
#ifdef KYTY_ENABLE_DEBUG_PRINTF
	if (Config::SpirvDebugPrintfEnabled()) {
		enabled_features[enabled_features_count++] = vk::ValidationFeatureEnableEXT::eDebugPrintf;
	}
#endif
	if (Config::GpuAssistedValidationEnabled()) {
		enabled_features[enabled_features_count++] = vk::ValidationFeatureEnableEXT::eGpuAssisted;
		LOGF("Vulkan GPU-assisted validation is enabled; expect a large slowdown\n");
		std::printf("Vulkan GPU-assisted validation is enabled; expect a large slowdown\n");
		std::fflush(stdout);
	}

	vk::ValidationFeaturesEXT validation_features {};
	validation_features.enabledValidationFeatureCount  = enabled_features_count;
	validation_features.pEnabledValidationFeatures     = enabled_features;

	vk::DebugUtilsMessengerCreateInfoEXT dbg_create_info {};
	dbg_create_info.pNext           = &validation_features;
	dbg_create_info.messageSeverity = vk::DebugUtilsMessageSeverityFlagBitsEXT::eVerbose |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eInfo |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eWarning |
	                                  vk::DebugUtilsMessageSeverityFlagBitsEXT::eError;
	dbg_create_info.messageType     = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral |
	                                  vk::DebugUtilsMessageTypeFlagBitsEXT::eValidation |
	                                  vk::DebugUtilsMessageTypeFlagBitsEXT::ePerformance;
	dbg_create_info.pfnUserCallback = VulkanDebugMessengerCallback;

	vk::InstanceCreateInfo inst_info {};
	inst_info.pNext                   = (r.enable_validation_layers ? &dbg_create_info : nullptr);
#if defined(__APPLE__)
	// MoltenVK requires VK_KHR_portability_enumeration + flag to surface
	// portability devices. Without this, enumeratePhysicalDevices hides the
	// MoltenVK adapter on some driver versions.
	if (HasExtension(r.available_extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
		if (!HasExtension(r.required_extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
			r.required_extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
		}
		inst_info.flags |= vk::InstanceCreateFlagBits::eEnumeratePortabilityKHR;
		LOGF("Vulkan instance: enabled %s\n", VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
	}
#endif
	const auto base_instance_count = r.required_extensions.size();
	Dlss::AppendExtensions(r.required_extensions, r.available_extensions, false);
	inst_info.pApplicationInfo        = &app_info;
	inst_info.enabledExtensionCount   = static_cast<uint32_t>(r.required_extensions.size());
	inst_info.ppEnabledExtensionNames = r.required_extensions.data();
	inst_info.enabledLayerCount =
	    (r.enable_validation_layers ? static_cast<uint32_t>(r.required_layers.size()) : 0);
	inst_info.ppEnabledLayerNames =
	    (r.enable_validation_layers ? r.required_layers.data() : nullptr);

	auto result = vk::createInstance(&inst_info, nullptr, &graphic_ctx.instance);
	if (result != vk::Result::eSuccess && r.required_extensions.size() > base_instance_count) {
		Log::WriteToConsoleAndLog(fmt::format(
		    "DLSS: vkCreateInstance failed ({}), retrying without NGX.\n", vk::to_string(result)));
		r.required_extensions.resize(base_instance_count);
		inst_info.enabledExtensionCount = static_cast<uint32_t>(base_instance_count);
		inst_info.ppEnabledExtensionNames = r.required_extensions.data();
		Dlss::Shutdown();
		graphic_ctx.instance = nullptr;
		result = vk::createInstance(&inst_info, nullptr, &graphic_ctx.instance);
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eErrorIncompatibleDriver:
			EXIT("Unable to find a compatible Vulkan Driver");
		default: EXIT("Could not create a Vulkan instance (for unknown reasons)");
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(graphic_ctx.instance);
	AddressBindingReportCreateMessenger(graphic_ctx.instance); // KYTY_ADDRESS_BINDING_REPORT

	if (r.enable_validation_layers) {
		dbg_create_info.pNext = nullptr;
		if (VulkanCreateDebugUtilsMessengerEXT(graphic_ctx.instance, &dbg_create_info, nullptr,
		                                       &graphic_ctx.debug_messenger) !=
		    vk::Result::eSuccess) {
			EXIT("Could not create debug messenger");
		}
	}

	vk::SurfaceKHR::CType native_surface = VK_NULL_HANDLE;
	if (!SDL_Vulkan_CreateSurface(window, static_cast<vk::Instance::CType>(graphic_ctx.instance),
	                              nullptr, &native_surface)) {
		EXIT("Could not create a Vulkan surface");
	}
	surface = native_surface;

	std::vector<const char*> device_extensions = {
	    VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
	    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, "VK_KHR_maintenance1"};

#if !defined(__APPLE__)
	device_extensions.push_back(VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME);
#endif

#ifdef KYTY_ENABLE_DEBUG_PRINTF
	if (Config::SpirvDebugPrintfEnabled()) {
		device_extensions.push_back(VK_KHR_SHADER_NON_SEMANTIC_INFO_EXTENSION_NAME);
	}
#endif

	std::string rejected_devices;
	VulkanFindPhysicalDevice(graphic_ctx.instance, surface, device_extensions, surface_capabilities,
	                         graphic_ctx.physical_device, graphic_ctx.queue_family,
	                         rejected_devices);

	if (graphic_ctx.physical_device == nullptr) {
		EXIT("Could not find suitable device:%s", rejected_devices.c_str());
	}

	vk::PhysicalDevicePushDescriptorProperties push_descriptor_properties {};
	vk::PhysicalDeviceProperties2              physical_device_properties {};
	physical_device_properties.pNext = &push_descriptor_properties;
	graphic_ctx.physical_device.getProperties2(&physical_device_properties);
	graphic_ctx.physical_device_properties = physical_device_properties.properties;
	graphic_ctx.max_push_descriptors       = push_descriptor_properties.maxPushDescriptors;
	graphic_ctx.physical_device.getMemoryProperties(&graphic_ctx.physical_device_memory_properties);
	const auto& device_properties = graphic_ctx.GetPhysicalDeviceProperties();

	LOGF("Select device: %s\n", device_properties.deviceName.data());
	if (const auto driver = device_properties.driverVersion; device_properties.vendorID == 0x10de) {
		LOGF("Vulkan driver: NVIDIA %u.%02u\n", (driver >> 22) & 0x3ffu, (driver >> 14) & 0xffu);
	} else {
		LOGF("Vulkan driver: vendor 0x%04x version %u.%u.%u (0x%08x)\n", device_properties.vendorID,
		     VK_VERSION_MAJOR(driver), VK_VERSION_MINOR(driver), VK_VERSION_PATCH(driver), driver);
	}
	switch (HangWatchdog::ResolveAutoForDevice(device_properties.vendorID, device_properties.deviceID,
	                                           device_properties.deviceName.data())) {
		case HangWatchdog::AutoResult::On:
			LOGF("Kyty hang watchdog: on for this RTX 50 GPU (KYTY_HANG_WATCHDOG=auto); if the picture stops "
			     "for 5 s it writes _HangTrace\\watchdog-*\\watchdog.txt\n");
			break;
		case HangWatchdog::AutoResult::Off:
			LOGF("Kyty hang watchdog: off, not an RTX 50 GPU (KYTY_HANG_WATCHDOG=auto)\n");
			break;
		case HangWatchdog::AutoResult::NotAuto: break;
	}

	const vk::PhysicalDeviceImageFormatInfo2 block_texel_view_info {
	    .format = vk::Format::eBc1RgbaUnormBlock,
	    .type = vk::ImageType::e2D,
	    .tiling = vk::ImageTiling::eOptimal,
	    .usage = vk::ImageUsageFlagBits::eSampled,
	    .flags = vk::ImageCreateFlagBits::eBlockTexelViewCompatible,
	};
	const auto block_texel_view_props =
	    graphic_ctx.physical_device.getImageFormatProperties2(block_texel_view_info);
	graphic_ctx.supports_block_texel_view = block_texel_view_props.result == vk::Result::eSuccess;
	LOGF("Block Texel View support: %s\n", graphic_ctx.supports_block_texel_view ? "Yes" : "No");

	{
		auto available_extensions = EnumerateVulkan<vk::ExtensionProperties>(
		    "vkEnumerateDeviceExtensionProperties",
		    [&](uint32_t* count, vk::ExtensionProperties* values) {
			    return graphic_ctx.physical_device.enumerateDeviceExtensionProperties(
			        nullptr, count, values);
		    });

#if defined(__APPLE__)
		for (const char* name: {"VK_KHR_portability_subset", VK_EXT_IMAGE_VIEW_MIN_LOD_EXTENSION_NAME}) {
			if (HasExtension(available_extensions, name)) {
				device_extensions.push_back(name);
			}
		}
#endif
		if (HasExtension(available_extensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
			graphic_ctx.memory_budget_ext_enabled = true;
		}
		// KYTY_INPLACE (renderer/cache/inplaceHeap.h): guest memory imported as Vulkan memory.
		// KYTY_BDA_LIVE_PAGES (bufferCacheLive.cpp), set at start to any value: the same import.
		const auto* inplace = std::getenv("KYTY_INPLACE");
		const auto* live    = std::getenv("KYTY_BDA_LIVE_PAGES");
		if ((inplace != nullptr && (std::strcmp(inplace, "1") == 0 || std::strcmp(inplace, "verify") == 0)) ||
		    (live != nullptr && live[0] != '\0')) {
			if (HasExtension(available_extensions, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
				device_extensions.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
				graphic_ctx.external_memory_host_enabled = true;
			} else {
				std::printf("Kyty in-place reads: VK_EXT_external_memory_host is not offered by this device\n");
			}
		}
#if defined(_WIN32)
		// KYTY_FULLSCREEN_EXCLUSIVE: the swapchain then tells the driver whether exclusive
		// fullscreen may be used (Swapchain::Create). The instance extension it needs was enabled
		// where available (VulkanGetExtensions).
		if (const int request = FullscreenExclusiveRequest(); request >= 0) {
			if (HasExtension(available_extensions, "VK_EXT_full_screen_exclusive") &&
			    HasExtension(r.required_extensions, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
				device_extensions.push_back("VK_EXT_full_screen_exclusive");
				graphic_ctx.full_screen_exclusive = request;
				std::printf("Fullscreen: exclusive fullscreen %s (KYTY_FULLSCREEN_EXCLUSIVE=%d)\n",
				            request == 0 ? "disallowed" : "allowed", request);
			} else {
				std::printf("Fullscreen: KYTY_FULLSCREEN_EXCLUSIVE ignored: the driver lacks "
				            "VK_EXT_full_screen_exclusive\n");
			}
		}
#endif
		// KYTY_RT_HW: host ray tracing of guest BVHs (NativeRayTracing); off by default.
		if (ShaderRecompiler::GetCodegenOptions().rt_hw &&
		    HasExtension(available_extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
		    HasExtension(available_extensions, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
		    HasExtension(available_extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
			device_extensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
			device_extensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
			device_extensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
		}
		// S_MEMREALTIME reads a shader clock (KYTY_REALTIME_CLOCK, default on; VulkanCreateDevice).
		if (ShaderRecompiler::GetCodegenOptions().realtime_clock &&
		    HasExtension(available_extensions, VK_KHR_SHADER_CLOCK_EXTENSION_NAME)) {
			device_extensions.push_back(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
		}
		if (DeviceFaultDiagnosticsEnabled()) {
		if (HasExtension(available_extensions, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME)) {
			device_extensions.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
			graphic_ctx.diagnostic_checkpoints_enabled = true;
		}
		if (HasExtension(available_extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		}
		if (HasExtension(available_extensions, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME)) {
			device_extensions.push_back(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
		}
		} else if (const auto* fault_only = std::getenv("KYTY_DEVICE_FAULT_EXT");
		           fault_only != nullptr && std::strcmp(fault_only, "0") != 0 && fault_only[0] != '\0' &&
		           HasExtension(available_extensions, VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) {
			// KYTY_DEVICE_FAULT_EXT=1 (diagnostic): only VK_EXT_device_fault, no checkpoints or NV
			// diagnostics config, so the game runs at full speed; a loss prints the fault info.
			device_extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		}
		// KYTY_PIPELINE_STATS (pipelineFeedback.h, diagnostic): the driver's per-pipeline statistics.
		if (PipelineStats::Requested()) {
			if (HasExtension(available_extensions, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
				device_extensions.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
			} else {
				std::printf("KYTY_PIPELINE_STATS: the driver lacks VK_KHR_pipeline_executable_properties\n");
			}
		}
		if (AddressBindingReportRequested() &&
		    HasExtension(available_extensions, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
		} else if (AddressBindingReportRequested()) {
			std::printf("KYTY_ADDRESS_BINDING_REPORT: the driver lacks VK_EXT_device_address_binding_report\n");
		}
		// KYTY_AFTERMATH=1: Nsight Aftermath crash dumps are enabled before the device is created and
		// need VK_NV_device_diagnostics_config (its flags are set in VulkanCreateDevice).
		if (Libs::Graphics::Aftermath::Requested() && Libs::Graphics::Aftermath::Initialize() &&
		    HasExtension(available_extensions, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME) &&
		    !HasExtension(device_extensions, VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME)) {
			device_extensions.push_back(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
		}
		// KYTY_GPU_BREADCRUMBS (gpuBreadcrumbs.h): buffer markers, in device-uncached memory where
		// VK_AMD_device_coherent_memory offers it (VulkanCreateDevice enables its feature).
		if (GpuBreadcrumbs::Requested(
		        HasExtension(available_extensions, VK_AMD_BUFFER_MARKER_EXTENSION_NAME),
		        graphic_ctx.diagnostic_checkpoints_enabled)) {
			device_extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
			graphic_ctx.gpu_breadcrumbs_requested = true;
			if (HasExtension(available_extensions, VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME)) {
				device_extensions.push_back(VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
			}
		}
		for (const auto* extension: {VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
		                             VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME,
		                             VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME,
		                             VK_EXT_MESH_SHADER_EXTENSION_NAME,
		                             VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME,
		                             VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME,
		                             VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME,
		                             VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME,
		                             VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME}) {
			if (HasExtension(available_extensions, extension)) {
				device_extensions.push_back(extension);
			}
		}
#if !defined(__APPLE__)
		// Dynamic colour-write enables and the depth-clip switch: without them (older drivers) the
		// renderer uses its MoltenVK path (GraphicContext::color_write_enable_enabled and
		// depth_clip_enable_enabled).
		for (const auto* extension:
		     {VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME}) {
			if (HasExtension(available_extensions, extension)) {
				device_extensions.push_back(extension);
			}
		}
#endif
		// Derivatives in compute shaders (IMAGE_GET_LOD); the NV extension has the same feature.
		if (HasExtension(available_extensions, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
			device_extensions.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
		} else if (HasExtension(available_extensions,
		                        VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
			device_extensions.push_back(VK_NV_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
		}
		// POPS pixel shaders (KYTY_POPS_INTERLOCK): fragment shader interlock.
		if (HasExtension(available_extensions, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
		}
		// Native 8-bit index buffers for indirect draws; the KHR and EXT features are identical.
		if (HasExtension(available_extensions, VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME)) {
			device_extensions.push_back(VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME);
		} else if (HasExtension(available_extensions, VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_INDEX_TYPE_UINT8_EXTENSION_NAME);
		}
		// Direct depth <-> color image copies (texture-cache reinterpretation without a staging
		// buffer). KYTY_DIRECT_IMAGE_COPY=0 or KYTY_DIRECT_IMAGE_COPY_M8=0 leaves it disabled.
		if (HasExtension(available_extensions, VK_KHR_MAINTENANCE_8_EXTENSION_NAME)) {
			const auto* all = std::getenv("KYTY_DIRECT_IMAGE_COPY");
			const auto* m8  = std::getenv("KYTY_DIRECT_IMAGE_COPY_M8");
			if ((all == nullptr || std::strcmp(all, "0") != 0) &&
			    (m8 == nullptr || std::strcmp(m8, "0") != 0)) {
				device_extensions.push_back(VK_KHR_MAINTENANCE_8_EXTENSION_NAME);
			}
		}
		// Graphics pipeline libraries (KYTY_PIPELINE_LIBRARY, pipeline/pipelineLibrary.h): only
		// enabled when requested, so the default device is unchanged.
		if (PipelineLibraryRequested() &&
		    HasExtension(available_extensions, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
		    HasExtension(available_extensions, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
			device_extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
			device_extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
		}
		if (HasExtension(available_extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
		    HasExtension(available_extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME)) {
			device_extensions.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
			device_extensions.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
		}
		// KYTY_EQAA_MIXED=1 (from usa-ratt/KytyPS5-GT7 18979e65b, df310f7a9): PS5 EQAA renders
		// colour at its fragment count and depth at its coverage count, through mixed attachment
		// samples. With NV's, the colour sample takes its own raster sample's coverage (TRUNCATE,
		// VK_NV_coverage_reduction_mode) where the device lists it; KYTY_COVERAGE_REDUCTION=merge
		// keeps MERGE.
		if (const char* eqaa = std::getenv("KYTY_EQAA_MIXED"); eqaa != nullptr && eqaa[0] == '1') {
			using MixedSamples = GraphicContext::MixedAttachmentSamples;
			if (HasExtension(available_extensions, VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME)) {
				device_extensions.push_back(VK_AMD_MIXED_ATTACHMENT_SAMPLES_EXTENSION_NAME);
				graphic_ctx.mixed_attachment_samples = MixedSamples::Amd;
			} else if (HasExtension(available_extensions,
			                        VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME)) {
				device_extensions.push_back(VK_NV_FRAMEBUFFER_MIXED_SAMPLES_EXTENSION_NAME);
				graphic_ctx.mixed_attachment_samples = MixedSamples::Nv;
				const char* reduction = std::getenv("KYTY_COVERAGE_REDUCTION");
				const bool  merge     = reduction != nullptr && std::strcmp(reduction, "merge") == 0;
				if (!merge &&
				    HasExtension(available_extensions, VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME) &&
				    VULKAN_HPP_DEFAULT_DISPATCHER
				            .vkGetPhysicalDeviceSupportedFramebufferMixedSamplesCombinationsNV !=
				        nullptr) {
					vk::PhysicalDeviceCoverageReductionModeFeaturesNV supported_reduction {};
					vk::PhysicalDeviceFeatures2                       reduction_query {};
					reduction_query.pNext = &supported_reduction;
					graphic_ctx.physical_device.getFeatures2(&reduction_query);
					const auto combinations =
					    EnumerateVulkan<vk::FramebufferMixedSamplesCombinationNV>(
					        "vkGetPhysicalDeviceSupportedFramebufferMixedSamplesCombinationsNV",
					        [&](uint32_t* count, vk::FramebufferMixedSamplesCombinationNV* values) {
						        return graphic_ctx.physical_device
						            .getSupportedFramebufferMixedSamplesCombinationsNV(count,
						                                                               values);
					        });
					std::string list;
					for (const auto& combination: combinations) {
						if (combination.coverageReductionMode !=
						    vk::CoverageReductionModeNV::eTruncate) {
							continue;
						}
						// The depth/stencil and colour counts are masks of the counts allowed.
						const auto raster = static_cast<uint32_t>(combination.rasterizationSamples);
						const auto depths = static_cast<uint32_t>(
						    static_cast<VkSampleCountFlags>(combination.depthStencilSamples));
						const auto colors = static_cast<uint32_t>(
						    static_cast<VkSampleCountFlags>(combination.colorSamples));
						graphic_ctx.coverage_truncate_combinations.push_back(
						    {raster, depths, colors});
						list += " " + std::to_string(raster) + "/" + std::to_string(depths) + "/" +
						        std::to_string(colors);
					}
					if (!graphic_ctx.coverage_truncate_combinations.empty()) {
						// The extension only with its feature (VulkanCreateDevice turns it on).
						if (supported_reduction.coverageReductionMode) {
							device_extensions.push_back(VK_NV_COVERAGE_REDUCTION_MODE_EXTENSION_NAME);
						} else {
							graphic_ctx.coverage_truncate_combinations.clear();
							list += " (not used: no coverageReductionMode feature)";
						}
					}
					LOGF("Vulkan coverage reduction TRUNCATE (raster samples/depth masks/colour "
					     "masks):%s\n",
					     list.empty() ? " none" : list.c_str());
				} else {
					LOGF("Vulkan coverage reduction: MERGE%s\n",
					     merge ? " (KYTY_COVERAGE_REDUCTION=merge)"
					           : " (no VK_NV_coverage_reduction_mode)");
				}
			}
			LOGF("Vulkan mixed attachment samples (KYTY_EQAA_MIXED=1): %s\n",
			     graphic_ctx.mixed_attachment_samples == MixedSamples::Amd  ? "AMD"
			     : graphic_ctx.mixed_attachment_samples == MixedSamples::Nv ? "NV"
			                                                                : "unsupported");
		}
		// KYTY_GPU_TIMING (diagnostic) and KYTY_EOP_TIMESTAMPS=gpu only: maps GPU timestamps to the
		// CPU clock and extends timestamp ordering guarantees across submissions. Not enabled for
		// normal play.
		if (const auto* calibration = GpuTiming::SelectCalibrationExtension(available_extensions);
		    calibration != nullptr) {
			device_extensions.push_back(calibration);
			GpuTiming::NoteCalibrationExtensionEnabled(calibration);
		}
		Vr::OpenXrAppendExtensions(device_extensions, available_extensions, true);
		const auto base_count = device_extensions.size();
		if (graphic_ctx.physical_device_properties.vendorID == 0x10deu) {
			Dlss::AppendExtensions(device_extensions, available_extensions, true);
		} else {
			Dlss::Shutdown();
		}
		graphic_ctx.device = VulkanCreateDevice(graphic_ctx, device_extensions, base_count);
	}
	if (graphic_ctx.device == nullptr) {
		EXIT("Could not create device");
	}
	VULKAN_HPP_DEFAULT_DISPATCHER.init(graphic_ctx.device);
	// KYTY_EMPTY_FS (pipelineFeedback.h): before any graphics pipeline.
	EmptyFragment::Configure(graphic_ctx.device, graphic_ctx.physical_device_properties.vendorID);
	// Diagnostic only (KYTY_GPU_OP_PROFILE / KYTY_GPU_OP_COUNTERS): wraps dispatcher entries.
	GpuOpProfiler::InstallHooks(graphic_ctx);
	// KYTY_CP_RECORDER_VERIFY ownership hooks wrap the GpuOpProfiler's.
	CommandRecorder::InstallVerifyHooks();
	// KYTY_CMD_GUARD command-buffer state hooks wrap both.
	CommandRecorder::InstallGuardHooks(graphic_ctx.device);
	graphic_ctx.device.getQueue(graphic_ctx.queue_family, 0, &graphic_ctx.queue);
	EXIT_IF(graphic_ctx.queue == nullptr);
	// KYTY_F32_FLUSH_HOST=nvidia: keep the switch only if this device passes its self-test (before
	// the renderer, and so the program cache and any translation, exists).
	SettleF32FlushHostSelfTest(graphic_ctx);
	Dlss::Init(graphic_ctx, VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr,
	           VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr);
	if (graphic_ctx.side_queue_index != 0) {
		graphic_ctx.device.getQueue(graphic_ctx.queue_family, graphic_ctx.side_queue_index,
		                            &graphic_ctx.side_queue);
		EXIT_IF(graphic_ctx.side_queue == nullptr);
	}
	if (graphic_ctx.transfer_queue_family != static_cast<uint32_t>(-1)) {
		graphic_ctx.device.getQueue(graphic_ctx.transfer_queue_family, 0,
		                            &graphic_ctx.transfer_queue);
		EXIT_IF(graphic_ctx.transfer_queue == nullptr);
	}
	if (graphic_ctx.gpu_breadcrumbs_requested) {
		GpuBreadcrumbs::Initialize(graphic_ctx, graphic_ctx.device_coherent_memory_enabled);
	}
	if (DeviceFaultDiagnosticsEnabled()) {
		PrintDeviceReport(graphic_ctx);
	}
	LogStabilitySwitches(graphic_ctx);

	if (!graphic_ctx.CreateAllocator()) {
		EXIT("Could not create Vulkan memory allocator");
	}

	graphic_ctx.submission_queue.Initialize(graphic_ctx);
	render_context = std::make_unique<RenderContext>(graphic_ctx);
	LibKernel::Memory::InstallGpuResources(render_context.get());
	// KYTY_SPEC_UNMAPPED_NULL (default on): a V# the renderer binds as empty specializes as null.
	if (const auto* env = std::getenv("KYTY_SPEC_UNMAPPED_NULL"); env == nullptr || std::strcmp(env, "0") != 0) {
		ShaderRecompiler::IR::SetUnmappedBufferProbe([](uint64_t base, uint64_t size) {
			// The question FindBuffers asks: a V# whose base no guest mapping holds binds as empty.
			return LibKernel::Memory::ClampRangeSizeQuiet(base, size) != 0;
		});
	}
	presenter = std::make_unique<Presenter>(*this);
	Vr::OpenXrStartSession(graphic_ctx);
}

void WindowContext::RefreshSurfaceCapabilities() {
	EXIT_IF(graphic_ctx.physical_device == nullptr || surface == nullptr);
	GetSurfaceCapabilities(graphic_ctx.physical_device, surface, surface_capabilities);
}

void WindowContext::RecreateSurface() {
	EXIT_IF(window == nullptr || graphic_ctx.instance == nullptr);
	if (surface != nullptr) {
		graphic_ctx.instance.destroySurfaceKHR(surface, nullptr);
		surface = nullptr;
	}
	vk::SurfaceKHR::CType native_surface = VK_NULL_HANDLE;
	if (!SDL_Vulkan_CreateSurface(window, static_cast<vk::Instance::CType>(graphic_ctx.instance),
	                              nullptr, &native_surface)) {
		EXIT("Could not recreate the Vulkan surface: %s\n", SDL_GetError());
	}
	surface = native_surface;
}

WindowContext::~WindowContext() {
	Vr::OpenXrShutdown();
	ShutdownSystemOverlayInput();
	presenter.reset();
	ShaderRecompiler::IR::SetUnmappedBufferProbe(nullptr);
	LibKernel::Memory::InstallGpuResources(nullptr);
	render_context.reset();
	Dlss::Shutdown();
	graphic_ctx.submission_queue.Shutdown();

	if (graphic_ctx.device != nullptr) {
		RequireVulkanSuccess(graphic_ctx.device.waitIdle(), "wait for Vulkan device shutdown");
		GpuBreadcrumbs::Shutdown(graphic_ctx);
		graphic_ctx.DestroyAllocator();
		graphic_ctx.device.destroy(nullptr);
		graphic_ctx.device = nullptr;
		graphic_ctx.queue  = nullptr;
	}
	if (surface != nullptr) {
		graphic_ctx.instance.destroySurfaceKHR(surface, nullptr);
		surface = nullptr;
	}
	if (graphic_ctx.debug_messenger != nullptr) {
		graphic_ctx.instance.destroyDebugUtilsMessengerEXT(graphic_ctx.debug_messenger, nullptr);
		graphic_ctx.debug_messenger = nullptr;
	}
	if (graphic_ctx.instance != nullptr) {
		graphic_ctx.instance.destroy(nullptr);
		graphic_ctx.instance        = nullptr;
		graphic_ctx.physical_device = nullptr;
	}
	if (window != nullptr) {
		SDL_DestroyWindow(window);
		window = nullptr;
	}
	SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
}

} // namespace Libs::Graphics
