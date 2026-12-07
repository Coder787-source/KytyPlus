#include "graphics/host_gpu/vulkanCommon.h"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-private-field"
#pragma clang diagnostic ignored "-Wunused-variable"
#endif

#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include "common/assert.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/emulatorConfig.h"
#include "common/bandwidthController.h"
#include "graphics/host_gpu/graphicContext.h"

#include <algorithm>
#include <cinttypes>
#include <vector>

namespace Libs::Graphics {

bool GraphicContext::CreateAllocator() {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(instance == nullptr || physical_device == nullptr || device == nullptr ||
	        allocator != nullptr);

	VmaVulkanFunctions functions {};
	functions.vkGetInstanceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr;
	functions.vkGetDeviceProcAddr   = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;

	VmaAllocatorCreateInfo info {};
	info.instance         = instance;
	info.physicalDevice   = physical_device;
	info.device           = device;
	info.pVulkanFunctions = &functions;
	info.vulkanApiVersion = VULKAN_TARGET_API_VERSION;
	info.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
	if (memory_budget_ext_enabled) {
		info.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	}

	const auto result = static_cast<vk::Result>(vmaCreateAllocator(&info, &allocator));
	if (result != vk::Result::eSuccess) {
		LOGF("vmaCreateAllocator failed: %s\n", vk::to_string(result).c_str());
		return false;
	}

	// iGPU auto-detection: once the physical-device properties are known, apply the
	// integrated-GPU performance floor (FSR 1.0 upscaler + texture LOD bias). force_igpu_mode
	// lets users opt in on discrete GPUs for testing.
	const bool is_integrated =
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eIntegratedGpu ||
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eVirtualGpu;
	const bool optimize_igpu = !Config::DisableIgpuMode() &&
	                           (is_integrated || Config::ForceIgpuMode());
	Config::ApplyIgpuDefaults(optimize_igpu);

	// Initialize the bandwidth-aware adaptive LOD controller. It reads the base bias
	// (after iGPU defaults were applied above) so it can relax back toward it when the
	// iGPU has headroom, and ramp up when bandwidth-starved.
	Config::BandwidthControllerInstance().Initialize(optimize_igpu,
	                                                 Config::GetTextureLodBias());

	// UMA detection: scan the memory types for one that is simultaneously device-local,
	// host-visible and host-coherent. That combination only exists on unified-memory
	// architectures (iGPUs / APU laptops / mini-PCs like the Minisforum UM870), where the
	// CPU and GPU share the same physical memory. On such devices a staging-buffer copy is
	// pure overhead — the GPU can read host-writable memory directly — so auto-enable the
	// staging bypass. An explicit user choice (UmaStagingBypass() already true/false) wins
	// over auto-detection: we only flip the flag when it is still at its default (false).
	if (!Config::UmaStagingBypass()) {
		const auto& mem_props = physical_device_memory_properties;
		bool        uma_heap = false;
		for (uint32_t i = 0; i < mem_props.memoryTypeCount && !uma_heap; i++) {
			const auto flags = mem_props.memoryTypes[i].propertyFlags;
			const bool device_local  = static_cast<bool>(flags & vk::MemoryPropertyFlagBits::eDeviceLocal);
			const bool host_visible  = static_cast<bool>(flags & vk::MemoryPropertyFlagBits::eHostVisible);
			const bool host_coherent = static_cast<bool>(flags & vk::MemoryPropertyFlagBits::eHostCoherent);
			if (device_local && host_visible && host_coherent) {
				uma_heap = true;
			}
		}
		if (uma_heap) {
			Config::SetUmaStagingBypass(true);
			LOGF("VMA: unified-memory (UMA) heap detected — UMA staging-bypass flag set\n");
		}
	}
	return true;
}

void GraphicContext::DestroyAllocator() {
	if (allocator == nullptr) {
		return;
	}
	vmaDestroyAllocator(allocator);
	allocator = nullptr;
}

void GraphicContext::LogMemoryBudget() const {
	if (allocator == nullptr || physical_device == nullptr) {
		return;
	}

	const auto& properties = GetPhysicalDeviceMemoryProperties();
	VmaBudget   budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	for (uint32_t i = 0; i < properties.memoryHeapCount; i++) {
		LOGF("VMA heap %u: usage=%" PRIu64 ", budget=%" PRIu64 ", allocation=%" PRIu64
		     ", blocks=%" PRIu64 "\n",
		     i, static_cast<uint64_t>(budgets[i].usage), static_cast<uint64_t>(budgets[i].budget),
		     static_cast<uint64_t>(budgets[i].statistics.allocationBytes),
		     static_cast<uint64_t>(budgets[i].statistics.blockBytes));
	}
}

// The driver keeps its own record of what the GPU was executing when it hung, and a device loss
// cannot be reproduced on demand, so this is the only chance to read it. The entry point is looked
// up rather than called through the generated bindings because the vendored C++ header does not
// wrap this extension.
void GraphicContext::LogDeviceFault() const {
	if (!device_fault_ext_enabled || device == nullptr) {
		LOGF("Device fault: not reported, the driver does not offer VK_EXT_device_fault\n");
		return;
	}
	auto query = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
	    VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(static_cast<VkDevice>(device),
	                                                      "vkGetDeviceFaultInfoEXT"));
	if (query == nullptr) {
		LOGF("Device fault: enabled but vkGetDeviceFaultInfoEXT could not be resolved\n");
		return;
	}
	VkDeviceFaultCountsEXT counts {};
	counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
	if (query(static_cast<VkDevice>(device), &counts, nullptr) != VK_SUCCESS) {
		LOGF("Device fault: the driver recorded nothing\n");
		return;
	}
	std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
	std::vector<VkDeviceFaultVendorInfoEXT>  vendors(counts.vendorInfoCount);
	VkDeviceFaultInfoEXT                     info {};
	info.sType         = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
	info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
	info.pVendorInfos  = vendors.empty() ? nullptr : vendors.data();
	if (query(static_cast<VkDevice>(device), &counts, &info) != VK_SUCCESS) {
		LOGF("Device fault: counts=%u/%u but the details could not be read\n",
		     counts.addressInfoCount, counts.vendorInfoCount);
		return;
	}
	LOGF("Device fault: %s (addresses=%u, vendor=%u)\n", info.description, counts.addressInfoCount,
	     counts.vendorInfoCount);
	for (const auto& address: addresses) {
		LOGF("\tdevice fault address: type=%d reported=0x%016" PRIx64 " precision=0x%016" PRIx64 "\n",
		     static_cast<int>(address.addressType), address.reportedAddress,
		     static_cast<uint64_t>(address.addressPrecision));
	}
	for (const auto& vendor: vendors) {
		LOGF("\tdevice fault vendor: \"%s\" code=0x%016" PRIx64 " data=0x%016" PRIx64 "\n",
		     vendor.description, vendor.vendorFaultCode, vendor.vendorFaultData);
	}
}

uint64_t GraphicContext::GetDeviceMemoryUsage() const {
	if (!CanReportMemoryUsage() || allocator == nullptr) {
		return 0;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	const bool discrete =
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	uint64_t usage = 0;
	for (uint32_t heap = 0; heap < physical_device_memory_properties.memoryHeapCount; heap++) {
		const bool device_local =
		    static_cast<bool>(physical_device_memory_properties.memoryHeaps[heap].flags &
		                      vk::MemoryHeapFlagBits::eDeviceLocal);
		if (!discrete || device_local) {
			usage += budgets[heap].usage;
		}
	}
	return usage;
}

uint64_t GraphicContext::GetTotalMemoryBudget() const {
	if (allocator == nullptr) {
		return 0;
	}
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
	vmaGetHeapBudgets(allocator, budgets);
	const bool discrete =
	    physical_device_properties.deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	uint64_t budget = 0;
	uint64_t local  = 0;
	uint64_t usage  = 0;
	for (uint32_t heap = 0; heap < physical_device_memory_properties.memoryHeapCount; heap++) {
		const auto& properties = physical_device_memory_properties.memoryHeaps[heap];
		const bool  device_local =
		    static_cast<bool>(properties.flags & vk::MemoryHeapFlagBits::eDeviceLocal);
		if (device_local) {
			local += properties.size;
		}
		if (!discrete || device_local) {
			budget += CanReportMemoryUsage() ? budgets[heap].budget : properties.size;
			usage += CanReportMemoryUsage() ? budgets[heap].usage : 0;
		}
	}
	if (discrete) {
		return budget - std::min<uint64_t>(budget / 8, 1024ull * 1024 * 1024);
	}
	constexpr uint64_t system_reserve = 8ull * 1024 * 1024 * 1024;
	const auto         available      = budget > usage ? budget - usage : uint64_t {0};
	return std::max(local, available > system_reserve ? available - system_reserve : uint64_t {0});
}

bool GraphicContext::CreateImage(const vk::ImageCreateInfo& image_info, VulkanImage& image,
                                 vk::Result* out_result) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(allocator == nullptr || image.image != nullptr || image.allocation != nullptr);

	VmaAllocationCreateInfo alloc_info {};
	alloc_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

	vk::Image::CType native_image = VK_NULL_HANDLE;
	const auto        result       = static_cast<vk::Result>(
	    vmaCreateImage(allocator, static_cast<const vk::ImageCreateInfo::NativeType*>(image_info),
	                   &alloc_info, &native_image, &image.allocation, nullptr));
	image.image = native_image;
	if (out_result != nullptr) {
		*out_result = result;
	}
	if (result != vk::Result::eSuccess) {
		LogMemoryBudget();
		return false;
	}

	image.format     = image_info.format;
	image.image_type = image_info.imageType;
	image.extent     = image_info.extent;
	image.layers     = image_info.arrayLayers;
	image.mip_levels = image_info.mipLevels;
	image.samples    = static_cast<uint32_t>(image_info.samples);
	image.usage      = image_info.usage;
	image.flags      = image_info.flags;
	image.state      = {.layout = image_info.initialLayout};
	image.subresource_states.clear();

	return true;
}

void GraphicContext::DeleteImage(VulkanImage& image) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(allocator == nullptr || image.image == nullptr || image.allocation == nullptr);

	vmaDestroyImage(allocator, image.image, image.allocation);
	image.image      = nullptr;
	image.allocation = nullptr;
}

} // namespace Libs::Graphics
