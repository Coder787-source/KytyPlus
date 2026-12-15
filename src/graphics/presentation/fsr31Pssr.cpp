#include "graphics/presentation/fsr31Pssr.h"
#include "common/logging/log.h"
#include "gpu_blit_shaders/gpu_pssr_capture_spv.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"

#include <cstdlib>
#include <string_view>

namespace Libs::Graphics {
namespace {
struct Region {
	uint32_t x, y, width, height;
};
static_assert(sizeof(Region) == 16);
} // namespace

Fsr31Pssr::~Fsr31Pssr() {
	const auto device = m_graphics.device;
	if (!device) return;
	if (m_tick) {
		Common::LockGuard lock(m_graphics.queue_mutex);
		(void)device.waitIdle();
	}
	for (size_t i = 0; i < m_images.size(); ++i) {
		if (m_views[i]) device.destroyImageView(m_views[i], nullptr);
		if (m_images[i].image) m_graphics.DeleteImage(m_images[i]);
	}
	if (m_pipeline) device.destroyPipeline(m_pipeline, nullptr);
	if (m_layout) device.destroyPipelineLayout(m_layout, nullptr);
	if (m_set) device.destroyDescriptorSetLayout(m_set, nullptr);
}

bool Fsr31Pssr::Available() {
	static const bool requested = [] {
		const char* value = std::getenv("KYTY_UPSCALER");
		return value && std::string_view(value) == "fsr31";
	}();
	if (!requested || m_disabled) return false;
	if (!m_graphics.storage_image_extended_formats_enabled || !m_upscaler.CanAttempt()) {
		m_disabled = true;
		Log::WriteToConsoleAndLog("FSR 3.1: PSSR capture requires extended storage formats and the Vulkan 3.1.3 provider.\n");
		return false;
	}
	return true;
}

bool Fsr31Pssr::CreatePipeline() {
	const auto device = m_graphics.device;
	std::array<vk::DescriptorSetLayoutBinding, 6> bindings {};
	for (uint32_t i = 0; i < bindings.size(); ++i) {
		bindings[i] = {i, i < 3 ? vk::DescriptorType::eSampledImage : vk::DescriptorType::eStorageImage,
		               1, vk::ShaderStageFlagBits::eCompute, nullptr};
	}
	vk::DescriptorSetLayoutCreateInfo set {};
	set.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
	set.bindingCount = static_cast<uint32_t>(bindings.size());
	set.pBindings = bindings.data();
	if (device.createDescriptorSetLayout(&set, nullptr, &m_set) != vk::Result::eSuccess) return false;
	const vk::PushConstantRange range {vk::ShaderStageFlagBits::eCompute, 0, sizeof(Region)};
	vk::PipelineLayoutCreateInfo layout {};
	layout.setLayoutCount = 1;
	layout.pSetLayouts = &m_set;
	layout.pushConstantRangeCount = 1;
	layout.pPushConstantRanges = &range;
	if (device.createPipelineLayout(&layout, nullptr, &m_layout) != vk::Result::eSuccess) return false;
	vk::ShaderModuleCreateInfo shader {};
	shader.codeSize = sizeof(GPU_PSSR_CAPTURE_SPV);
	shader.pCode = GPU_PSSR_CAPTURE_SPV;
	vk::ShaderModule module = nullptr;
	if (device.createShaderModule(&shader, nullptr, &module) != vk::Result::eSuccess) return false;
	vk::ComputePipelineCreateInfo create {};
	create.stage.stage = vk::ShaderStageFlagBits::eCompute;
	create.stage.module = module;
	create.stage.pName = "main";
	create.layout = m_layout;
	const auto result = device.createComputePipelines(nullptr, 1, &create, nullptr, &m_pipeline);
	device.destroyShaderModule(module, nullptr);
	return result == vk::Result::eSuccess;
}

bool Fsr31Pssr::Prepare(uint32_t index, uint32_t width, uint32_t height, vk::Format format) {
	auto& image = m_images[index];
	auto& view = m_views[index];
	if (view && image.extent.width == width && image.extent.height == height) return true;
	if (view) {
		m_graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
	}
	if (image.image) m_graphics.DeleteImage(image);
	vk::ImageCreateInfo info {};
	info.imageType = vk::ImageType::e2D;
	info.format = format;
	info.extent = {width, height, 1};
	info.mipLevels = info.arrayLayers = 1;
	info.samples = vk::SampleCountFlagBits::e1;
	info.usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage;
	if (index == 3) info.usage |= vk::ImageUsageFlagBits::eTransferSrc;
	vk::ImageFormatProperties props {};
	if (m_graphics.GetImageFormatProperties(format, info.imageType, info.tiling, info.usage, {}, &props) !=
	        vk::Result::eSuccess || width > props.maxExtent.width || height > props.maxExtent.height ||
	    !m_graphics.CreateImage(info, image)) return false;
	vk::ImageViewCreateInfo desc {};
	desc.image = image.image;
	desc.format = format;
	desc.viewType = vk::ImageViewType::e2D;
	desc.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	return m_graphics.device.createImageView(&desc, nullptr, &view) == vk::Result::eSuccess;
}

void Fsr31Pssr::Transition(vk::CommandBuffer cmd, unsigned index, vk::ImageLayout layout,
                          vk::AccessFlags2 access) {
	auto& image = m_images[index];
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask = image.state.access_mask;
	barrier.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
	barrier.dstAccessMask = access;
	barrier.oldLayout = image.state.layout;
	barrier.newLayout = layout;
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = image.image;
	barrier.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dep {};
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers = &barrier;
	cmd.pipelineBarrier2(dep);
	image.state = {barrier.dstStageMask, access, layout};
}

vk::ImageView Fsr31Pssr::Run(CommandBuffer& buffer, const Pssr::Request& request,
                             const std::array<vk::ImageView, 3>& views, uint32_t width, uint32_t height) {
	auto& scheduler = buffer.GetContext().GetCommandScheduler();
	const auto tick = scheduler.CurrentTick();
	if (!Available() || !scheduler.Owns(buffer) || !FsrPssrMetadataValid(request, width, height) ||
	    !views[0] || !views[1] || !views[2] || (m_tick && tick <= m_tick)) return nullptr;
	// Never overwrite descriptors, release images or resize the history while in flight.
	if (m_tick) scheduler.Wait(m_tick);
	const auto w = request.width;
	const auto h = request.height;
	if ((!m_pipeline && !CreatePipeline()) ||
	    !Prepare(0, w, h, vk::Format::eR16G16B16A16Sfloat) ||
	    !Prepare(1, w, h, vk::Format::eR32Sfloat) ||
	    !Prepare(2, w, h, vk::Format::eR16G16Sfloat) ||
	    !Prepare(3, width, height, vk::Format::eR16G16B16A16Sfloat)) {
		m_disabled = true;
		Log::WriteToConsoleAndLog("FSR 3.1: could not create PSSR capture resources. Using the normal PSSR pass.\n");
		return nullptr;
	}
	m_tick = tick;
	auto cmd = buffer.Handle();
	for (unsigned i = 0; i < 4; ++i) {
		Transition(cmd, i, vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
	}
	std::array<vk::DescriptorImageInfo, 6> images {};
	std::array<vk::WriteDescriptorSet, 6> writes {};
	for (uint32_t i = 0; i < writes.size(); ++i) {
		images[i] = {nullptr, i < 3 ? views[i] : m_views[i - 3], vk::ImageLayout::eGeneral};
		writes[i].dstBinding = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType = i < 3 ? vk::DescriptorType::eSampledImage : vk::DescriptorType::eStorageImage;
		writes[i].pImageInfo = &images[i];
	}
	const Region region {request.x, request.y, w, h};
	cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
	cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, m_layout, 0,
	                         static_cast<uint32_t>(writes.size()), writes.data());
	cmd.pushConstants(m_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(region), &region);
	cmd.dispatch((w + 7) / 8, (h + 7) / 8, 1);
	scheduler.GetDynamicState().Invalidate();
	for (unsigned i = 0; i < 3; ++i) {
		Transition(cmd, i, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	}
	const auto now = std::chrono::steady_clock::now();
	const auto delta = std::chrono::duration<float, std::milli>(now - m_last).count();
	auto in = FsrPssrParameters(request, delta, m_owner != request.context);
	in.color = &m_images[0];
	in.depth = &m_images[1];
	in.motion = &m_images[2];
	in.output = &m_images[3];
	in.verified = true;
	const auto result = m_upscaler.Dispatch(buffer, in, 0.2f);
	if (result != Fsr31Upscaler::Result::Success) {
		// No guest attachment was handed to the SDK, even on a partial dispatch.
		m_disabled = true;
		Log::WriteToConsoleAndLog("FSR 3.1: temporal PSSR dispatch failed. Using the normal PSSR pass.\n");
		return nullptr;
	}
	m_owner = request.context;
	m_last = now;
	// FFX returns external resources in the supplied layouts. The PSSR resolve
	// reads the FP16 output at 1:1 and applies the guest output-channel mapping.
	Transition(buffer.Handle(), 3, vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead);
	return m_views[3];
}

} // namespace Libs::Graphics
