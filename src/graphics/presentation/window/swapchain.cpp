#include "common/alignment.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_video_out_overlay_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/fsr31Upscaler.h"
#include "graphics/presentation/fsr31InputCapture.h"
#include "graphics/presentation/fsr31TitleHook.h"
#include "graphics/presentation/fsrUpscaler.h"
#include "graphics/presentation/performanceHud.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/windowInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fmt/format.h>
#include <limits>
#include <memory>
#include <vector>
#include <vulkan/vk_platform.h>
#include <vulkan/vulkan_format_traits.hpp>

// IWYU pragma: no_include <intrin.h>

namespace Libs::Graphics {

// Reports from Mac testers are pasted terminal output, and LOGF only reaches the log file, so the
// presentation diagnosis below has to be written to both.
#define PRESENT_PROBE_LOG(...) Log::WriteToConsoleAndLog(::fmt::format(__VA_ARGS__))

// Two black screens look identical from the window: the guest never fills the frame it flips, or
// the frame is filled and the window server never shows it. The probe reports the blank/real split
// for the whole session. Readback samples are non-destructive and use only supported image usages.
constexpr uint64_t kPresentProbeLead  = 8;
constexpr uint64_t kPresentProbeEvery = 600;

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view         = nullptr;
	uint64_t      present_tick = 0;
	vk::Semaphore producer_semaphore = nullptr;
	uint64_t      producer_tick = 0;
	bool          busy         = false;
	bool          hdr          = false;
	bool          blank        = false;
	bool          temporal     = false;
	uint32_t      render_width = 0;
	uint32_t      render_height = 0;

	void Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format);
	void Transit(vk::CommandBuffer command, vk::ImageLayout layout, vk::AccessFlags2 access);
	void CopyFrom(CommandBuffer& command, Image& source);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler)
	    : m_window(window), m_scheduler(scheduler) {}
	~FramePool() {
		m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
		for (auto& frame: m_frames) {
			m_window.graphic_ctx.device.destroyImageView(frame->view, nullptr);
			if (frame->image.image != nullptr) {
				m_window.graphic_ctx.DeleteImage(frame->image);
			}
		}
	}
	KYTY_CLASS_NO_COPY(FramePool);

	void Initialize(uint32_t count, vk::Format format) {
		if (count == 0 || format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires at least one frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!m_frames.empty()) {
			EXIT("prepared-frame pool was initialized twice\n");
		}
		m_format = format;
		m_frames.reserve(count);
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
	}

	void SetFormat(vk::Format format) {
		if (format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool requires a presentation format\n");
		}
		Common::LockGuard lock(m_mutex);
		m_format = format;
	}

	vk::Format GetFormat() {
		Common::LockGuard lock(m_mutex);
		if (m_format == vk::Format::eUndefined) {
			EXIT("prepared-frame pool has no presentation format\n");
		}
		return m_format;
	}

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format) {
		m_mutex.Lock();
		if (m_frames.empty()) {
			EXIT("prepared-frame pool was used before swapchain initialization\n");
		}
		// A synchronized flip may need more frames than the swapchain has images.
		// Queue capacity bounds growth; waiting here can prevent its master from recording.
		if (m_free.empty()) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
		const auto compatible = std::ranges::find_if(m_free, [&](const auto* frame) {
			return frame->image.extent.width == extent.width &&
			       frame->image.extent.height == extent.height && frame->image.format == format;
		});
		auto*      frame      = compatible == m_free.end() ? m_free.back() : *compatible;
		if (compatible != m_free.end()) {
			*compatible = m_free.back();
		}
		m_free.pop_back();
		if (frame->busy) {
			EXIT("prepared-frame pool returned an invalid frame\n");
		}
		frame->busy = true;
		m_mutex.Unlock();

		m_scheduler.Wait(frame->present_tick);
		return frame;
	}

	void ValidateForPresent(Presenter::Frame* frame) {
		Common::LockGuard lock(m_mutex);
		if (frame == nullptr || !frame->busy) {
			EXIT("prepared frame has invalid presentation ownership\n");
		}
	}

	void Release(Presenter::Frame* frame) {
		if (frame == nullptr) {
			EXIT("cannot release a null prepared frame\n");
		}
		Common::LockGuard lock(m_mutex);
		if (!frame->busy) {
			EXIT("prepared frame was released twice\n");
		}
		frame->busy = false;
		m_free.push_back(frame);
	}

private:
	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
};

void Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst        = image;
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format;
	if (compatible) {
		return;
	}

	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	if (dst.image != nullptr) {
		graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
		graphics.DeleteImage(dst);
	}

	vk::ImageCreateInfo create {};
	create.sType         = vk::StructureType::eImageCreateInfo;
	create.imageType     = vk::ImageType::e2D;
	create.extent        = {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
	               vk::ImageUsageFlagBits::eSampled;
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	if (!graphics.CreateImage(create, dst)) {
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
}

void Presenter::Frame::Transit(vk::CommandBuffer command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = access == vk::AccessFlagBits2::eTransferRead ||
	                                access == vk::AccessFlagBits2::eTransferWrite
	                            ? vk::PipelineStageFlagBits2::eTransfer
	                            : vk::PipelineStageFlagBits2::eAllCommands;
	constexpr auto writes = vk::AccessFlagBits2::eTransferWrite |
	                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eMemoryWrite;
	if (image.state.layout == layout && image.state.access_mask == access &&
	    !static_cast<bool>(image.state.access_mask & writes)) {
		return;
	}
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask                    = image.state.pl_stage;
	barrier.srcAccessMask                   = image.state.access_mask;
	barrier.dstStageMask                    = stage;
	barrier.dstAccessMask                   = access;
	barrier.oldLayout                       = image.state.layout;
	barrier.newLayout                       = layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image.image;
	barrier.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {stage, access, layout};
	image.subresource_states.clear();
}

void Presenter::Frame::CopyFrom(CommandBuffer& command_buffer, Image& source) {
	auto& scheduler = command_buffer.GetScheduler();
	producer_semaphore = scheduler.GetMasterSemaphore().Handle();
	producer_tick = scheduler.CurrentTick();
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {},
	               command);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, source.backing.layers};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, image.layers};
	copy.extent         = {std::min(source.backing.extent.width, image.extent.width),
	                       std::min(source.backing.extent.height, image.extent.height), 1};
	EXIT_IF(copy.srcSubresource.layerCount != copy.dstSubresource.layerCount);
	command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
	                  vk::ImageLayout::eTransferDstOptimal, copy);
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	auto& scheduler = command_buffer.GetScheduler();
	producer_semaphore = scheduler.GetMasterSemaphore().Handle();
	producer_tick = scheduler.CurrentTick();
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

class Swapchain final {
public:
	enum class Status : uint8_t { Success, Recreate, SurfaceLost };

	Swapchain(WindowContext& window, uint32_t queue_index): m_window(window) {
		window.graphic_ctx.device.getQueue(window.graphic_ctx.queue_family, queue_index, &m_queue);
		EXIT_IF(m_queue == nullptr);
	}
	~Swapchain();
	KYTY_CLASS_NO_COPY(Swapchain);

	void                 Create();
	void                 Recreate(bool surface_lost = false);
	[[nodiscard]] bool   NeedsResize() const;
	[[nodiscard]] Status AcquireNextImage(CommandScheduler& scheduler);
	[[nodiscard]] bool   PrepareSystemOverlay();
	void     RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
	                               const Presenter::Layer& overlay, bool draw_system_overlay);
	uint64_t Submit(CommandScheduler& scheduler);
	uint64_t SubmitPrepared(CommandScheduler& scheduler) {
		return scheduler.Submit({}, m_queue, QueueMutex());
	}
	[[nodiscard]] Status Present();
	// Records a copy of the frame that is about to be blitted, then reads it back once the
	// submission has run. Whether the presented pixels are black is the one question a screenshot
	// of the window cannot answer, and it separates "the guest drew black" from "the window shows
	// nothing". Sampling the swapchain image in the same submission separates a dropped blit from a
	// window server that never displays what it is given.
	void BeginProbeSample(vk::CommandBuffer command, const Presenter::Frame* source);
	void ProbeDestination(vk::CommandBuffer command, vk::Image image,
	                      const vk::ImageSubresourceRange& range);
	void FinishProbeSample(CommandScheduler& scheduler, uint64_t tick);

	[[nodiscard]] uint32_t ImageCount() const noexcept {
		return static_cast<uint32_t>(m_images.size());
	}
	[[nodiscard]] vk::Format Format() const noexcept { return m_format; }
	[[nodiscard]] bool IsHdrSupported() const noexcept { return m_hdr_supported.load(); }
	bool SetHdr(bool hdr) {
		const bool changed = m_hdr_active != (hdr && IsHdrSupported());
		m_hdr_requested = hdr;
		return changed;
	}

private:
	Common::Mutex& QueueMutex() {
		return m_queue == m_window.graphic_ctx.queue ? m_window.graphic_ctx.queue_mutex
		                                            : m_queue_mutex;
	}
	vk::SurfaceFormatKHR SelectFormat();
	void Destroy();
	void DrawOverlay(vk::CommandBuffer command, const Presenter::Layer& layer);

	WindowContext&   m_window;
	vk::Queue        m_queue = nullptr;
	Common::Mutex    m_queue_mutex;
	std::array<std::pair<vk::Semaphore, uint64_t>, 2> m_producers {};
	vk::SwapchainKHR m_handle = nullptr;
	vk::Format       m_format = vk::Format::eUndefined;
	vk::ColorSpaceKHR m_color_space = vk::ColorSpaceKHR::eSrgbNonlinear;
	std::atomic_bool m_hdr_supported {false};
	bool             m_hdr_requested = false;
	bool             m_hdr_active    = false;
	vk::Extent2D     m_extent {};
	// Drawable pixel size observed when this swapchain was created.
	vk::Extent2D                   m_window_extent {};
	std::vector<vk::Image>         m_images;
	std::vector<vk::ImageView>     m_image_views;
	std::vector<vk::Semaphore>     m_image_acquired;
	std::vector<uint64_t>          m_image_acquired_ticks;
	std::vector<vk::Semaphore>     m_render_complete;
	std::unique_ptr<SystemOverlay> m_system_overlay;
	// Each acquired-semaphore slot has private descriptors, UBOs and scratch images.
	// AcquireNextImage waits for that slot's last submission before reuse.
	std::vector<std::unique_ptr<FsrUpscaler>> m_spatial_upscalers;
	std::vector<bool> m_spatial_failed;
	vk::DescriptorSetLayout        m_overlay_descriptors = nullptr;
	vk::PipelineLayout             m_overlay_layout      = nullptr;
	vk::Pipeline                   m_overlay_pipeline    = nullptr;
	vk::Sampler                    m_overlay_sampler     = nullptr;
	uint32_t                       m_image_index         = static_cast<uint32_t>(-1);
	uint32_t                       m_frame_index         = 0;
	uint64_t                       m_probe_presents      = 0;
	uint64_t                       m_probe_blank         = 0;
	uint64_t                       m_probe_real          = 0;
	bool                           m_probe_last_blank    = true;
	vk::Buffer       m_probe_buffer = nullptr;
	VmaAllocation    m_probe_alloc  = nullptr;
	void*            m_probe_mapped = nullptr;
	uint64_t         m_probe_size   = 0;
	uint64_t         m_probe_src_size = 0;
	uint64_t         m_probe_dst_offset = 0;
	uint64_t         m_probe_dst_size   = 0;
	uint32_t         m_probe_samples = 0;
	vk::Extent2D     m_probe_extent {};
	vk::Format       m_probe_format = vk::Format::eUndefined;
	bool             m_probe_reading = false;
	bool             m_probe_destination_supported = false;
	void             ReleaseProbeBuffer();
};

struct Presenter::Impl {
	Impl(WindowContext& owner, uint32_t queue_index)
	    : renderer(*owner.render_context), window(owner), swapchain(owner, queue_index),
	      present_scheduler(renderer, owner.graphic_ctx), frames(owner, present_scheduler) {
		EXIT_IF(owner.render_context == nullptr);
		swapchain.Create();
		frames.Initialize(swapchain.ImageCount(), swapchain.Format());
	}

	void RecoverSwapchain(Swapchain::Status status) {
		PRESENT_PROBE_LOG("Recovering Vulkan swapchain{}\n",
		                  status == Swapchain::Status::SurfaceLost ? " and surface" : "");
		swapchain.Recreate(status == Swapchain::Status::SurfaceLost);
		frames.SetFormat(swapchain.Format());
	}

	Image& ResolveSurface(const ImageInfo& info) {
		TextureCache::ImageDesc desc {};
		desc.info                  = info;
		desc.view_info.format      = info.pixel_format;
		desc.view_info.type        = vk::ImageViewType::e2D;
		desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
		desc.view_info.base_level  = 0;
		desc.view_info.level_count = 1;
		desc.view_info.base_layer  = 0;
		desc.view_info.layer_count = 1;
		desc.view_info.usage       = vk::ImageUsageFlagBits::eTransferSrc;
		desc.type                  = TextureCache::BindingType::VideoOut;

		auto&      cache      = renderer.GetTextureCache();
		const auto image_id   = cache.FindImage(desc);
		auto&      image      = cache.GetImage(image_id);
		image.usage.video_out = true;
		cache.UpdateImage(image_id);
		return image;
	}
	void Present();

	RenderContext&        renderer;
	WindowContext&        window;
	Fsr31InputCapture     temporal_capture;
	Fsr31Upscaler         temporal_upscaler;
	Swapchain             swapchain;
	CommandScheduler      present_scheduler;
	FramePool             frames;
	Common::Mutex         present_mutex;
	std::array<Layer, 2>  layers {};
	std::atomic<uint64_t> presented_overlay_revision {0};
};

vk::SurfaceFormatKHR Swapchain::SelectFormat() {
	const auto& formats    = m_window.surface_capabilities.formats;
	auto&       graphics   = m_window.graphic_ctx;
	const auto  hdr_format = std::ranges::find_if(formats, [&](const auto& candidate) {
		return candidate.colorSpace == vk::ColorSpaceKHR::eHdr10St2084EXT &&
		       IsHdrSwapchainFormat(candidate.format) &&
		       static_cast<bool>(
		           graphics.GetFormatProperties(candidate.format).optimalTilingFeatures &
		           vk::FormatFeatureFlagBits::eBlitDst);
	});
	m_hdr_supported        = Config::HdrEnabled() && hdr_format != formats.end();
	m_hdr_active           = m_hdr_requested && IsHdrSupported();
	if (m_hdr_active) {
		return *hdr_format;
	}
	if (Config::HdrEnabled() && !IsHdrSupported()) {
		LOGF("HDR10 surface unavailable; using SDR output\n");
	}
	if (formats.size() == 1 && formats.front().format == vk::Format::eUndefined) {
		return {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
	}
	for (const auto& candidate: formats) {
		if (candidate.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear) {
			continue;
		}
		switch (candidate.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eR8G8B8A8Unorm: return candidate;
			default: break;
		}
	}
	EXIT("no supported UNORM swapchain format\n");
}

void Swapchain::Create() {
	auto& graphics = m_window.graphic_ctx;
	EXIT_IF(graphics.device == nullptr);
	EXIT_IF(m_window.surface == nullptr);

	// Capture the size before querying surface capabilities. If the window changes
	// during creation, the next presentation will detect the newer size.
	{
		Common::LockGuard lock(m_window.mutex);
		m_window_extent = {graphics.screen_width, graphics.screen_height};
	}
	EXIT_IF(m_window_extent.width == 0);
	EXIT_IF(m_window_extent.height == 0);
	m_window.RefreshSurfaceCapabilities();
	const auto& surface = m_window.surface_capabilities;
	EXIT_NOT_IMPLEMENTED(surface.formats.empty());

	m_extent = surface.capabilities.currentExtent;
	if (m_extent.width == std::numeric_limits<uint32_t>::max()) {
		m_extent.width =
		    std::clamp(m_window_extent.width, surface.capabilities.minImageExtent.width,
		               surface.capabilities.maxImageExtent.width);
		m_extent.height =
		    std::clamp(m_window_extent.height, surface.capabilities.minImageExtent.height,
		               surface.capabilities.maxImageExtent.height);
	}
	uint32_t image_count = surface.capabilities.minImageCount + 1;
	if (surface.capabilities.maxImageCount != 0) {
		image_count = std::min(image_count, surface.capabilities.maxImageCount);
	}
	const auto transform =
	    surface.capabilities.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
	        ? vk::SurfaceTransformFlagBitsKHR::eIdentity
	        : surface.capabilities.currentTransform;
	const auto composite =
	    surface.capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
	        ? vk::CompositeAlphaFlagBitsKHR::eOpaque
	        : vk::CompositeAlphaFlagBitsKHR::eInherit;

	const auto format = SelectFormat();
	m_format            = format.format;
	m_color_space       = format.colorSpace;
	const auto swapchain_features = graphics.GetFormatProperties(m_format).optimalTilingFeatures;
	if (!static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)) {
		EXIT("swapchain format cannot be a blit destination: format=%d\n",
		     static_cast<int>(m_format));
	}

	vk::SwapchainCreateInfoKHR create_info {};
	create_info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
	create_info.surface          = m_window.surface;
	create_info.minImageCount    = image_count;
	create_info.imageFormat      = format.format;
	create_info.imageColorSpace  = format.colorSpace;
	create_info.imageExtent      = m_extent;
	create_info.imageArrayLayers = 1;
	create_info.imageUsage =
	    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
	// Swapchain readback is legal only when the surface supports transfer-source usage.
	m_probe_destination_supported = static_cast<bool>(
	    surface.capabilities.supportedUsageFlags & vk::ImageUsageFlagBits::eTransferSrc) &&
	    static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eTransferSrc);
	if (m_probe_destination_supported) {
		create_info.imageUsage |= vk::ImageUsageFlagBits::eTransferSrc;
	}
	create_info.imageSharingMode = vk::SharingMode::eExclusive;
	create_info.preTransform     = transform;
	create_info.compositeAlpha   = composite;
	switch (Config::GetPresentMode()) {
		case Config::PresentMode::Mailbox:
			create_info.presentMode = vk::PresentModeKHR::eMailbox;
			break;
		case Config::PresentMode::Immediate:
			create_info.presentMode = vk::PresentModeKHR::eImmediate;
			break;
		case Config::PresentMode::Fifo:
		default: create_info.presentMode = vk::PresentModeKHR::eFifo; break;
	}
	if (std::find(surface.present_modes.begin(), surface.present_modes.end(),
	              create_info.presentMode) == surface.present_modes.end()) {
		LOGF("warning: requested present mode is unavailable; falling back to Fifo\n");
		create_info.presentMode = vk::PresentModeKHR::eFifo;
	}
	create_info.clipped = VK_TRUE;
	RequireVulkanSuccess(graphics.device.createSwapchainKHR(&create_info, nullptr, &m_handle),
	                     "vkCreateSwapchainKHR");
	EXIT_IF(m_handle == nullptr);
	// A PQ surface shown on a display that is not in HDR mode reaches the player as a black
	// window, and until now the choice was only written to the log file, which Mac reports do not
	// include. Name the colour space next to the content that decides it.
	PRESENT_PROBE_LOG("Vulkan presentation: {} format={} colorspace={} extent={}x{} images={} "
	                   "mode={} hdr_config={} hdr_supported={} hdr_requested={}\n",
	                   m_hdr_active ? "HDR10 (PQ)" : "SDR", vk::to_string(m_format),
	                   vk::to_string(m_color_space), m_extent.width, m_extent.height, image_count,
	                   vk::to_string(create_info.presentMode), Config::HdrEnabled(),
	                   IsHdrSupported(), m_hdr_requested);

	m_images = EnumerateVulkan<vk::Image>(
	    "vkGetSwapchainImagesKHR", [&](uint32_t* count, vk::Image* images) {
		    return graphics.device.getSwapchainImagesKHR(m_handle, count, images);
	    });
	EXIT_NOT_IMPLEMENTED(m_images.empty());

	m_image_views.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		vk::ImageViewCreateInfo view {};
		view.sType                           = vk::StructureType::eImageViewCreateInfo;
		view.image                           = m_images[i];
		view.viewType                        = vk::ImageViewType::e2D;
		view.format                          = m_format;
		view.components                      = {};
		view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
		view.subresourceRange.baseArrayLayer = 0;
		view.subresourceRange.baseMipLevel   = 0;
		view.subresourceRange.layerCount     = 1;
		view.subresourceRange.levelCount     = 1;
		RequireVulkanSuccess(graphics.device.createImageView(&view, nullptr, &m_image_views[i]),
		                     "vkCreateImageView");
		EXIT_IF(m_image_views[i] == nullptr);
	}

	vk::SemaphoreCreateInfo semaphore_info {};
	semaphore_info.sType = vk::StructureType::eSemaphoreCreateInfo;
	m_image_acquired.resize(m_images.size());
	m_image_acquired_ticks.assign(m_images.size(), 0);
	m_spatial_upscalers.resize(m_images.size());
	m_spatial_failed.assign(m_images.size(), false);
	m_render_complete.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_image_acquired[i]),
		    "create swapchain image-acquired semaphore");
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_render_complete[i]),
		    "create swapchain render-complete semaphore");
	}
	m_image_index = static_cast<uint32_t>(-1);
	m_frame_index = 0;
}

Swapchain::~Swapchain() {
	Destroy();
}

void Swapchain::Destroy() {
	if (m_handle == nullptr && m_image_acquired.empty() && m_render_complete.empty() &&
	    m_image_views.empty()) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;

	{
		Common::LockGuard queue_lock(QueueMutex());
		RequireVulkanSuccess(m_queue.waitIdle(), "wait for swapchain queue");
	}
	ReleaseProbeBuffer();
	m_spatial_upscalers.clear();
	m_spatial_failed.clear();
	if (m_system_overlay != nullptr) {
		m_system_overlay->ReleaseVulkan();
	}
	graphics.device.destroyPipeline(m_overlay_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(m_overlay_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(m_overlay_descriptors, nullptr);
	graphics.device.destroySampler(m_overlay_sampler, nullptr);
	m_overlay_pipeline    = nullptr;
	m_overlay_layout      = nullptr;
	m_overlay_descriptors = nullptr;
	m_overlay_sampler     = nullptr;

	for (const auto semaphore: m_image_acquired) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto semaphore: m_render_complete) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto view: m_image_views) {
		if (view != nullptr) {
			graphics.device.destroyImageView(view, nullptr);
		}
	}
	if (m_handle != nullptr) {
		graphics.device.destroySwapchainKHR(m_handle, nullptr);
	}

	m_handle        = nullptr;
	m_format        = vk::Format::eUndefined;
	m_extent        = {};
	m_window_extent = {};
	m_image_index   = static_cast<uint32_t>(-1);
	m_frame_index   = 0;
	m_images.clear();
	m_image_views.clear();
	m_image_acquired.clear();
	m_image_acquired_ticks.clear();
	m_render_complete.clear();
}

void Swapchain::Recreate(bool surface_lost) {
	Destroy();
	if (surface_lost) {
#if defined(__APPLE__)
		// Surface recreation goes through SDL_Vulkan_CreateSurface, which touches the
		// window's view/layer and must run on the main thread on macOS.
		EXIT_IF(!SDL_RunOnMainThread(
		    [](void* window) { static_cast<WindowContext*>(window)->RecreateSurface(); }, &m_window,
		    true));
#else
		m_window.RecreateSurface();
#endif
	}
	Create();
}

bool Swapchain::NeedsResize() const {
	Common::LockGuard lock(m_window.mutex);
	return m_window_extent.width != m_window.graphic_ctx.screen_width ||
	       m_window_extent.height != m_window.graphic_ctx.screen_height;
}

Swapchain::Status Swapchain::AcquireNextImage(CommandScheduler& scheduler) {
	EXIT_IF(m_handle == nullptr || m_frame_index >= m_image_acquired.size());
	// Repeated frames can wrap the semaphore ring without acquiring a new source frame.
	// Wait for the submission that consumed this slot before signaling it again.
	scheduler.Wait(m_image_acquired_ticks[m_frame_index]);
	m_image_index     = static_cast<uint32_t>(-1);
	const auto result = m_window.graphic_ctx.device.acquireNextImageKHR(
	    m_handle, std::numeric_limits<uint64_t>::max(), m_image_acquired[m_frame_index], nullptr,
	    &m_image_index);
	switch (result) {
	case vk::Result::eSuccess: break;
	case vk::Result::eSuboptimalKHR:
		LOGF("vkAcquireNextImageKHR returned vk::Result::eSuboptimalKHR\n");
		return Status::Recreate;
	case vk::Result::eErrorOutOfDateKHR:
		LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorOutOfDateKHR\n");
		return Status::Recreate;
	case vk::Result::eErrorUnknown:
		LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorUnknown\n");
		return Status::Recreate;
	case vk::Result::eErrorSurfaceLostKHR:
		LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorSurfaceLostKHR\n");
		return Status::SurfaceLost;
	default: EXIT("vkAcquireNextImageKHR failed: %s\n", vk::to_string(result).c_str());
	}
	EXIT_IF(m_image_index >= m_images.size());
	return Status::Success;
}

bool Swapchain::PrepareSystemOverlay() {
	if (m_system_overlay == nullptr) {
		m_system_overlay = std::make_unique<SystemOverlay>(m_window.graphic_ctx);
	}
	return m_system_overlay->PrepareFrame(m_extent, m_format, ImageCount());
}

void Swapchain::DrawOverlay(vk::CommandBuffer command, const Presenter::Layer& layer) {
	auto device = m_window.graphic_ctx.device;
	if (m_overlay_pipeline == nullptr) {
		vk::SamplerCreateInfo sampler {};
		sampler.magFilter    = vk::Filter::eLinear;
		sampler.minFilter    = vk::Filter::eLinear;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_overlay_sampler),
		                     "create video-out overlay sampler");
		const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
		                                              1, vk::ShaderStageFlagBits::eFragment};
		vk::DescriptorSetLayoutCreateInfo    descriptors {};
		descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptors.bindingCount = 1;
		descriptors.pBindings    = &binding;
		RequireVulkanSuccess(
		    device.createDescriptorSetLayout(&descriptors, nullptr, &m_overlay_descriptors),
		    "create video-out overlay descriptor layout");
		const vk::PushConstantRange alpha {vk::ShaderStageFlagBits::eFragment, 0, sizeof(uint32_t)};
		vk::PipelineLayoutCreateInfo layout {};
		layout.setLayoutCount         = 1;
		layout.pSetLayouts            = &m_overlay_descriptors;
		layout.pushConstantRangeCount = 1;
		layout.pPushConstantRanges    = &alpha;
		RequireVulkanSuccess(device.createPipelineLayout(&layout, nullptr, &m_overlay_layout),
		                     "create video-out overlay pipeline layout");
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_OVERLAY_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = VK_TRUE;
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
		                            vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &m_format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = m_overlay_layout;
		RequireVulkanSuccess(
		    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &m_overlay_pipeline),
		    "create video-out overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
	}
	auto& frame = *layer.frame;
	if (frame.view == nullptr) {
		vk::ImageViewCreateInfo view {};
		view.image            = frame.image.image;
		view.viewType         = vk::ImageViewType::e2D;
		view.format           = frame.image.format;
		view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		RequireVulkanSuccess(device.createImageView(&view, nullptr, &frame.view),
		                     "create video-out overlay image view");
	}
	const vk::DescriptorImageInfo image {m_overlay_sampler, frame.view,
	                                     vk::ImageLayout::eShaderReadOnlyOptimal};
	vk::WriteDescriptorSet        write {};
	write.dstBinding      = 0;
	write.descriptorCount = 1;
	write.descriptorType  = vk::DescriptorType::eCombinedImageSampler;
	write.pImageInfo      = &image;
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_overlay_layout, 0, 1, &write);
	const uint32_t flags = (layer.premultiplied_alpha ? 1u : 0u) |
	                       (m_hdr_active ? 2u : 0u) | (frame.hdr ? 4u : 0u) |
	                       (frame.image.format == vk::Format::eR16G16B16A16Sfloat ? 8u : 0u);
	command.pushConstants(m_overlay_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(flags), &flags);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, m_overlay_pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = m_image_views[m_image_index];
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	const vk::Viewport viewport {
	    0.0f, 0.0f, static_cast<float>(m_extent.width), static_cast<float>(m_extent.height),
	    0.0f, 1.0f};
	const vk::Rect2D scissor {{0, 0}, m_extent};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &scissor);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
                                      const Presenter::Layer& overlay, bool draw_system_overlay) {
	m_producers = {};
	if (source != nullptr) {
		m_producers[0] = {source->producer_semaphore, source->producer_tick};
	}
	if (overlay.frame != nullptr) {
		m_producers[1] = {overlay.frame->producer_semaphore, overlay.frame->producer_tick};
	}
	EXIT_IF(m_image_index >= m_images.size());
	const bool blank   = source == nullptr || source->blank;
	++m_probe_presents;
	(blank ? m_probe_blank : m_probe_real)++;
	const bool changed = blank != m_probe_last_blank;
	m_probe_last_blank = blank;
	if (m_probe_presents <= kPresentProbeLead || changed ||
	    m_probe_presents % kPresentProbeEvery == 0) {
		PRESENT_PROBE_LOG("[present-probe] #{} ({} blank, {} real) image={}/{} swapchain={}x{} "
		                  "format={} colorspace={} hdr={} source={} {}x{} format={} overlay={}\n",
		                  m_probe_presents, m_probe_blank, m_probe_real, m_image_index, ImageCount(),
		                  m_extent.width, m_extent.height, vk::to_string(m_format),
		                  vk::to_string(m_color_space), m_hdr_active,
		                  source != nullptr ? (blank ? "blank" : "frame") : "none",
		                  source != nullptr ? source->image.extent.width : 0u,
		                  source != nullptr ? source->image.extent.height : 0u,
		                  source != nullptr ? vk::to_string(source->image.format) : "none",
		                  overlay.frame != nullptr ? "layer" : "none");
	}
	auto       vk_command      = command.Handle();
	const bool draw_overlay    = overlay.frame != nullptr;
	const bool draw_attachment = draw_overlay || draw_system_overlay;
	if (source != nullptr) {
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal,
		                vk::AccessFlagBits2::eTransferRead);
	}
	if (draw_overlay) {
		overlay.frame->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                       vk::AccessFlagBits2::eShaderRead);
	}

	vk::ImageMemoryBarrier to_transfer {};
	to_transfer.sType                           = vk::StructureType::eImageMemoryBarrier;
	to_transfer.dstAccessMask                   = vk::AccessFlagBits::eTransferWrite;
	to_transfer.oldLayout                       = vk::ImageLayout::eUndefined;
	to_transfer.newLayout                       = vk::ImageLayout::eTransferDstOptimal;
	to_transfer.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.image                           = m_images[m_image_index];
	to_transfer.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_transfer.subresourceRange.baseMipLevel   = 0;
	to_transfer.subresourceRange.levelCount     = 1;
	to_transfer.subresourceRange.baseArrayLayer = 0;
	to_transfer.subresourceRange.layerCount     = 1;
	// Match the acquire wait stage so the layout transition cannot precede acquisition.
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0,
	                           nullptr, 0, nullptr, 1, &to_transfer);

	if (source != nullptr) {
		vk::ImageBlit region {};
		region.srcSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.srcSubresource.mipLevel       = 0;
		region.srcSubresource.baseArrayLayer = 0;
		region.srcSubresource.layerCount     = 1;
		region.srcOffsets[1].x               = static_cast<int>(source->image.extent.width);
		region.srcOffsets[1].y               = static_cast<int>(source->image.extent.height);
		region.srcOffsets[1].z               = 1;
		region.dstSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
		region.dstSubresource.mipLevel       = 0;
		region.dstSubresource.baseArrayLayer = 0;
		region.dstSubresource.layerCount     = 1;
		region.dstOffsets[1].x               = static_cast<int>(m_extent.width);
		region.dstOffsets[1].y               = static_cast<int>(m_extent.height);
		region.dstOffsets[1].z               = 1;
		const auto requested_filter = Config::GetPresentFilter();
		const auto features = m_window.graphic_ctx.GetFormatProperties(source->image.format).optimalTilingFeatures;
		const bool linear_supported = static_cast<bool>(
		    features & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
		const auto filter = requested_filter == Config::PresentFilter::Nearest || !linear_supported
		                        ? vk::Filter::eNearest : vk::Filter::eLinear;
		g_present_nearest.store(filter == vk::Filter::eNearest, std::memory_order_relaxed);
		const auto method = Config::GetUpscalerMethod();
		const auto src_width = source->image.extent.width;
		const auto src_height = source->image.extent.height;
		const auto dst_width = Config::GetFsrOutputWidth() ? Config::GetFsrOutputWidth() : m_extent.width;
		const auto dst_height = Config::GetFsrOutputHeight() ? Config::GetFsrOutputHeight() : m_extent.height;
		const auto limit = m_window.graphic_ctx.GetPhysicalDeviceProperties().limits.maxImageDimension2D;
		bool spatial = false;
		// Do not run SDR spatial shaders on HDR frames or downscale through EASU.
		if (method != Config::UpscalerMethod::Off && !source->temporal && !source->blank && !source->hdr && !m_hdr_active &&
		    linear_supported && dst_width >= src_width && dst_height >= src_height &&
		    (dst_width > src_width || dst_height > src_height) &&
		    dst_width <= limit && dst_height <= limit &&
		    !m_spatial_failed[m_frame_index]) {
			auto& fsr = m_spatial_upscalers[m_frame_index];
			if (!fsr) {
				fsr = std::make_unique<FsrUpscaler>();
				if (!fsr->Create(m_window.graphic_ctx)) {
					fsr.reset();
					m_spatial_failed[m_frame_index] = true;
				}
			}
			if (fsr) {
				if (!source->view) {
					vk::ImageViewCreateInfo view {};
					view.image = source->image.image;
					view.viewType = vk::ImageViewType::e2D;
					view.format = source->image.format;
					view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
					if (m_window.graphic_ctx.device.createImageView(&view, nullptr, &source->view) !=
					    vk::Result::eSuccess) {
						source->view = nullptr;
					}
				}
				if (source->view) {
					spatial = fsr->Dispatch(vk_command, source->image, source->view,
					                        m_images[m_image_index], m_format, src_width, src_height,
					                        dst_width, dst_height, m_extent.width, m_extent.height,
					                        Config::GetUpscalerSharpness());
				}
				if (!spatial) {
					// Dispatch failure occurs before recording GPU commands.
					fsr.reset();
					m_spatial_failed[m_frame_index] = true;
				}
			}
		}
		g_present_temporal.store(source->temporal, std::memory_order_relaxed);
		g_present_spatial.store(spatial, std::memory_order_relaxed);
		g_present_upscale_extent.store(spatial ? ((static_cast<uint64_t>(dst_width) << 32) | dst_height) : 0,
		                               std::memory_order_relaxed);
		static std::atomic_bool warned_temporal {false};
		static std::atomic_bool warned_cubic {false};
		if (method == Config::UpscalerMethod::Fsr31 && !source->temporal &&
		    !warned_temporal.exchange(true, std::memory_order_relaxed)) {
			PRESENT_PROBE_LOG("FSR 3.1: no verified guest temporal inputs; using spatial or blit fallback\\n");
		}
		if (!spatial && requested_filter == Config::PresentFilter::Cubic &&
		    !warned_cubic.exchange(true, std::memory_order_relaxed)) {
			PRESENT_PROBE_LOG("Cubic presentation unavailable; using supported linear/nearest blit\\n");
		}
		if (!spatial) {
			if (source->image.format == m_format &&
			    src_width == m_extent.width && src_height == m_extent.height) {
				vk::ImageCopy copy {};
				copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
				copy.dstSubresource = copy.srcSubresource;
				copy.extent = {m_extent.width, m_extent.height, 1};
				vk_command.copyImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
				                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, copy);
			} else {
				vk_command.blitImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
				                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1,
				                     &region, filter);
			}
		}
		BeginProbeSample(vk_command, source);
	} else {
		g_present_temporal.store(false, std::memory_order_relaxed);
		g_present_spatial.store(false, std::memory_order_relaxed);
		g_present_upscale_extent.store(0, std::memory_order_relaxed);
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal,
		                           &black, 1, &to_transfer.subresourceRange);
	}

	ProbeDestination(vk_command, m_images[m_image_index], to_transfer.subresourceRange);
	if (m_probe_reading) {
		vk::MemoryBarrier readback {};
		readback.srcAccessMask = vk::AccessFlagBits::eTransferWrite;
		readback.dstAccessMask = vk::AccessFlagBits::eHostRead;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
		                           vk::PipelineStageFlagBits::eHost, vk::DependencyFlags {}, 1, &readback,
		                           0, nullptr, 0, nullptr);
	}

	vk::ImageMemoryBarrier to_present {};
	to_present.sType               = vk::StructureType::eImageMemoryBarrier;
	to_present.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_present.dstAccessMask       = draw_attachment ? vk::AccessFlagBits::eColorAttachmentRead |
	                                                       vk::AccessFlagBits::eColorAttachmentWrite
	                                                 : vk::AccessFlagBits::eMemoryRead;
	to_present.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_present.newLayout           = draw_attachment ? vk::ImageLayout::eColorAttachmentOptimal
	                                                 : vk::ImageLayout::ePresentSrcKHR;
	to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.image               = m_images[m_image_index];
	to_present.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_present.subresourceRange.baseMipLevel   = 0;
	to_present.subresourceRange.levelCount     = 1;
	to_present.subresourceRange.baseArrayLayer = 0;
	to_present.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           draw_attachment ? vk::PipelineStageFlagBits::eColorAttachmentOutput
	                                           : vk::PipelineStageFlagBits::eAllCommands,
	                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                           &to_present);
	if (draw_attachment) {
		if (draw_overlay) {
			DrawOverlay(vk_command, overlay);
			if (draw_system_overlay) {
				to_present.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;
				to_present.oldLayout     = vk::ImageLayout::eColorAttachmentOptimal;
				vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
				                           vk::PipelineStageFlagBits::eColorAttachmentOutput,
				                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0,
				                           nullptr, 1, &to_present);
			}
		}
		if (draw_system_overlay) {
			m_system_overlay->Record(vk_command, m_image_views[m_image_index]);
		}
		to_present.srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite;
		to_present.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		to_present.oldLayout     = vk::ImageLayout::eColorAttachmentOptimal;
		to_present.newLayout     = vk::ImageLayout::ePresentSrcKHR;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
		                           vk::PipelineStageFlagBits::eAllCommands,
		                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
		                           &to_present);
	}
}

uint64_t Swapchain::Submit(CommandScheduler& scheduler) {
	EXIT_IF(m_frame_index >= m_image_acquired.size() || m_image_index >= m_render_complete.size());
	SubmitInfo submit;
	submit.AddWait(m_image_acquired[m_frame_index], 1, vk::PipelineStageFlagBits::eTransfer);
	if (m_queue != m_window.graphic_ctx.queue) {
		for (const auto& [semaphore, tick]: m_producers) {
			if (semaphore == nullptr || tick == 0) continue;
			bool merged = false;
			for (uint32_t i = 0; i < submit.num_wait_semaphores; ++i) {
				if (submit.wait_semaphores[i] == semaphore) {
					submit.wait_ticks[i] = std::max(submit.wait_ticks[i], tick);
					merged = true;
					break;
				}
			}
			if (!merged) submit.AddWait(semaphore, tick);
		}
	}
	submit.AddSignal(m_render_complete[m_image_index]);
	const auto tick                       = scheduler.Submit(submit, m_queue, QueueMutex());
	m_image_acquired_ticks[m_frame_index] = tick;
	return tick;
}

Swapchain::Status Swapchain::Present() {
	EXIT_IF(m_image_index >= m_render_complete.size());
	const auto         ready = m_render_complete[m_image_index];
	vk::PresentInfoKHR present {};
	present.sType              = vk::StructureType::ePresentInfoKHR;
	present.swapchainCount     = 1;
	present.pSwapchains        = &m_handle;
	present.pImageIndices      = &m_image_index;
	present.pWaitSemaphores    = &ready;
	present.waitSemaphoreCount = 1;

	vk::Result result;
	{
		Common::LockGuard lock(QueueMutex());
		result = m_queue.presentKHR(&present);
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkQueuePresentKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_frame_index = (m_frame_index + 1u) % static_cast<uint32_t>(m_images.size());
	return Status::Success;
}

namespace {
constexpr uint32_t kPresentCheckLead  = 4;
constexpr uint64_t kPresentCheckEvery = 1200;
constexpr uint32_t kPresentCheckMax   = 12;

// Bytes that are not zero, and a hash of the pixels. A frame the guest never wrote reads back as
// all zero; a frame that was written but dropped by the blit reads back lit at the source and empty
// at the destination.
[[nodiscard]] std::pair<uint64_t, uint64_t> ProbeContent(const uint8_t* bytes, uint64_t offset,
                                                         uint64_t size) {
	uint64_t lit  = 0;
	uint64_t hash = 14695981039346656037ull;
	for (uint64_t index = 0; index < size; ++index) {
		lit += bytes[offset + index] != 0;
	}
	for (uint64_t index = 0; index + 4 <= size; index += 4) {
		uint32_t pixel = 0;
		std::memcpy(&pixel, bytes + offset + index, sizeof(pixel));
		hash = (hash ^ pixel) * 1099511628211ull;
	}
	return {lit, hash};
}
} // namespace

void Swapchain::ReleaseProbeBuffer() {
	auto& graphics = m_window.graphic_ctx;
	if (m_probe_buffer != nullptr) {
		vmaDestroyBuffer(graphics.allocator, m_probe_buffer, m_probe_alloc);
	}
	m_probe_alloc = nullptr;
	m_probe_buffer = nullptr;
	m_probe_mapped = nullptr;
	m_probe_size   = 0;
	m_probe_reading = false;
	m_probe_src_size = 0;
	m_probe_dst_size = 0;
	m_probe_dst_offset = 0;
}

void Swapchain::BeginProbeSample(vk::CommandBuffer command, const Presenter::Frame* source) {
#if !defined(__APPLE__)
	// Full-frame GPU readbacks are diagnostic only; avoid synchronous stalls in ordinary gameplay.
	if (!Config::GraphicsDebugDumpEnabled() && !Config::VulkanValidationEnabled()) {
		return;
	}
#endif
	if (source == nullptr || source->blank || m_probe_samples >= kPresentCheckMax ||
	    m_probe_reading) {
		return;
	}
	const bool first_frames = m_probe_real <= kPresentCheckLead;
	const bool periodic     = m_probe_presents % kPresentCheckEvery == 0;
	if (!first_frames && !periodic) {
		return;
	}
	const auto src_element = vk::blockSize(source->image.format);
	const auto dst_element = vk::blockSize(m_format);
	if (src_element == 0 || dst_element == 0 || vk::isCompressed(source->image.format) ||
	    vk::isCompressed(m_format)) {
		return;
	}
	const uint64_t src_size = static_cast<uint64_t>(src_element) * source->image.extent.width *
	                          source->image.extent.height;
	const uint64_t dst_size = m_probe_destination_supported
	                              ? static_cast<uint64_t>(dst_element) * m_extent.width * m_extent.height
	                              : 0;
	const uint64_t dst_offset = Common::AlignUp(src_size, 256ull);
	if (src_size == 0) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;
	if (dst_offset + dst_size > m_probe_size) {
		ReleaseProbeBuffer();
		vk::BufferCreateInfo buffer_info {};
		buffer_info.size  = dst_offset + dst_size;
		buffer_info.usage = vk::BufferUsageFlagBits::eTransferDst;
		VmaAllocationCreateInfo alloc_info {};
		alloc_info.flags =
		    VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
		alloc_info.usage          = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
		alloc_info.preferredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
		VmaAllocationInfo allocated {};
		VkBuffer          native = VK_NULL_HANDLE;
		if (vmaCreateBuffer(graphics.allocator, static_cast<const VkBufferCreateInfo*>(buffer_info),
		                    &alloc_info, &native, &m_probe_alloc, &allocated) != VK_SUCCESS) {
			ReleaseProbeBuffer();
			return;
		}
		m_probe_buffer = native;
		m_probe_mapped = allocated.pMappedData;
		m_probe_size   = allocated.size;
	}
	if (m_probe_mapped == nullptr || dst_offset + dst_size > m_probe_size) {
		return;
	}
	const vk::BufferImageCopy region {
	    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
	    .imageExtent      = {source->image.extent.width, source->image.extent.height, 1},
	};
	command.copyImageToBuffer(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
	                          m_probe_buffer, 1, &region);
	m_probe_extent    = {source->image.extent.width, source->image.extent.height};
	m_probe_format    = source->image.format;
	m_probe_src_size  = src_size;
	m_probe_dst_offset = dst_offset;
	m_probe_dst_size   = dst_size;
	m_probe_reading   = true;
	++m_probe_samples;
}

void Swapchain::ProbeDestination(vk::CommandBuffer command, vk::Image image,
                                 const vk::ImageSubresourceRange& range) {
	if (!m_probe_reading || m_probe_dst_size == 0) {
		return;
	}
	vk::ImageMemoryBarrier to_source {};
	to_source.sType               = vk::StructureType::eImageMemoryBarrier;
	to_source.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_source.dstAccessMask       = vk::AccessFlagBits::eTransferRead;
	to_source.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_source.newLayout           = vk::ImageLayout::eTransferSrcOptimal;
	to_source.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_source.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_source.image               = image;
	to_source.subresourceRange    = range;
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                        vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0, nullptr,
	                        0, nullptr, 1, &to_source);
	const vk::BufferImageCopy region {
	    .bufferOffset     = m_probe_dst_offset,
	    .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
	    .imageExtent      = {m_extent.width, m_extent.height, 1},
	};
	command.copyImageToBuffer(image, vk::ImageLayout::eTransferSrcOptimal, m_probe_buffer, 1,
	                          &region);
	std::swap(to_source.srcAccessMask, to_source.dstAccessMask);
	std::swap(to_source.oldLayout, to_source.newLayout);
	command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                        vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0, nullptr,
	                        0, nullptr, 1, &to_source);
}

void Swapchain::FinishProbeSample(CommandScheduler& scheduler, uint64_t tick) {
	if (!m_probe_reading) {
		return;
	}
	m_probe_reading = false;
	scheduler.Wait(tick);
	// HOST_COHERENT is only preferred by the allocator, not guaranteed.
	if (vmaInvalidateAllocation(m_window.graphic_ctx.allocator, m_probe_alloc, 0,
	                            VK_WHOLE_SIZE) != VK_SUCCESS) {
		PRESENT_PROBE_LOG("[present-check] readback invalidation failed\n");
		return;
	}
	const auto* bytes = static_cast<const uint8_t*>(m_probe_mapped);
	const auto  src   = ProbeContent(bytes, 0, m_probe_src_size);
	const auto  at    = [&](uint64_t offset) {
		return fmt::format("{:02x}{:02x}{:02x}{:02x}", bytes[offset], bytes[offset + 1],
		                   bytes[offset + 2], bytes[offset + 3]);
	};
	if (m_probe_dst_size == 0) {
		PRESENT_PROBE_LOG("[present-check] real={} src={}x{} {} lit={}/{} hash={:016x} first={} | "
		                  "dst=unsupported transfer-source usage\n",
		                  m_probe_real, m_probe_extent.width, m_probe_extent.height,
		                  vk::to_string(m_probe_format), src.first, m_probe_src_size, src.second,
		                  at(0));
		return;
	}
	const auto dst = ProbeContent(bytes, m_probe_dst_offset, m_probe_dst_size);
	PRESENT_PROBE_LOG("[present-check] real={} src={}x{} {} lit={}/{} hash={:016x} first={} | "
	                  "dst={}x{} {} lit={}/{} hash={:016x} first={}\n",
	                  m_probe_real, m_probe_extent.width, m_probe_extent.height,
	                  vk::to_string(m_probe_format), src.first, m_probe_src_size, src.second,
	                  at(0), m_extent.width, m_extent.height, vk::to_string(m_format), dst.first,
	                  m_probe_dst_size, dst.second, at(m_probe_dst_offset));
}

Presenter::Presenter(WindowContext& window): Presenter(window, 0) {}

Presenter::Presenter(WindowContext& window, uint32_t queue_index)
    : m_impl(std::make_unique<Impl>(window, queue_index)) {}

Presenter::~Presenter() = default;

Presenter::Frame& Presenter::PrepareFrame(CommandBuffer& buffer, const ImageInfo& info, bool hdr,
                                          const Fsr31FrameInputs* temporal) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer.IsInvalid());
	const auto host_temporal = FsrTitleTakeFrame(buffer.GetScheduler(), info);
	std::optional<Fsr31FrameInputs> captured;
	if (Config::GetUpscalerMethod() == Config::UpscalerMethod::Fsr31 && !temporal && !hdr) {
		Common::LockGuard render_lock(m_impl->renderer.GetMutex());
		if (m_impl->temporal_capture.Enabled() && m_impl->temporal_upscaler.CanAttempt()) {
			captured = m_impl->temporal_capture.Capture(buffer, m_impl->renderer.GetTextureCache(), info, host_temporal ? &*host_temporal : nullptr);
			if (captured) temporal = &*captured;
		}
	}
	if (Config::GetUpscalerMethod() == Config::UpscalerMethod::Fsr31 && temporal && !hdr) {
		Fsr31Upscaler::Result result;
		{
			Common::LockGuard render_lock(m_impl->renderer.GetMutex());
			buffer.EndRendering();
			result = m_impl->temporal_upscaler.Dispatch(buffer, *temporal, Config::GetUpscalerSharpness());
		}
		if (captured && result == Fsr31Upscaler::Result::DispatchError) m_impl->temporal_capture.Disable();
		if (result == Fsr31Upscaler::Result::Success) {
			auto& output = *temporal->output;
			auto* frame = m_impl->frames.Acquire({output.extent.width, output.extent.height}, output.format);
			frame->hdr = false;
			frame->blank = false;
			frame->temporal = true;
			frame->render_width = temporal->color->extent.width;
			frame->render_height = temporal->color->extent.height;
			Common::LockGuard render_lock(m_impl->renderer.GetMutex());
			frame->Configure(m_impl->window.graphic_ctx, {output.extent.width, output.extent.height}, output.format);
			auto& scheduler = buffer.GetScheduler();
			frame->producer_semaphore = scheduler.GetMasterSemaphore().Handle();
			frame->producer_tick = scheduler.CurrentTick();
			auto command = buffer.Handle();
			frame->Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
			vk::ImageMemoryBarrier2 barrier {};
			barrier.srcStageMask = vk::PipelineStageFlagBits2::eAllCommands;
			barrier.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
			barrier.dstStageMask = vk::PipelineStageFlagBits2::eTransfer;
			barrier.dstAccessMask = vk::AccessFlagBits2::eTransferRead;
			barrier.oldLayout = vk::ImageLayout::eGeneral;
			barrier.newLayout = vk::ImageLayout::eTransferSrcOptimal;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = output.image;
			barrier.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
			vk::DependencyInfo dependency {};
			dependency.imageMemoryBarrierCount = 1;
			dependency.pImageMemoryBarriers = &barrier;
			command.pipelineBarrier2(dependency);
			vk::ImageCopy copy {};
			copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
			copy.dstSubresource = copy.srcSubresource;
			copy.extent = output.extent;
			command.copyImage(output.image, vk::ImageLayout::eTransferSrcOptimal, frame->image.image,
			                  vk::ImageLayout::eTransferDstOptimal, copy);
			barrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
			barrier.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
			barrier.dstStageMask = vk::PipelineStageFlagBits2::eAllCommands;
			barrier.dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
			barrier.oldLayout = vk::ImageLayout::eTransferSrcOptimal;
			barrier.newLayout = vk::ImageLayout::eGeneral;
			command.pipelineBarrier2(dependency);
			output.state = {barrier.dstStageMask, barrier.dstAccessMask, barrier.newLayout};
			return *frame;
		}
	}
	m_impl->temporal_upscaler.InvalidateHistory();
	auto frame_format = info.pixel_format;
	switch (frame_format) {
		case vk::Format::eR8G8B8A8Srgb: frame_format = vk::Format::eR8G8B8A8Unorm; break;
		case vk::Format::eB8G8R8A8Srgb: frame_format = vk::Format::eB8G8R8A8Unorm; break;
		default: break;
	}
	auto* frame = m_impl->frames.Acquire({info.extent.width, info.extent.height}, frame_format);
	frame->hdr   = hdr;
	frame->blank = false;
	frame->temporal = false;
	frame->render_width = info.extent.width;
	frame->render_height = info.extent.height;
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	auto&             image = m_impl->ResolveSurface(info);
	if (image.backing.format == vk::Format::eUndefined) {
		EXIT("unsupported presentation source, image=%p\n", static_cast<const void*>(&image));
	}
	frame->Configure(m_impl->window.graphic_ctx,
	                 {image.backing.extent.width, image.backing.extent.height}, frame_format);
	frame->CopyFrom(buffer, image);
	return *frame;
}

Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
                                               CommandBuffer* producer) {
	KYTY_PROFILER_FUNCTION();
	auto              format = m_impl->frames.GetFormat();
	auto*             frame  = m_impl->frames.Acquire({width, height}, format);
	frame->hdr   = false;
	frame->blank = true;
	frame->temporal = false;
	frame->render_width = width;
	frame->render_height = height;
	frame->Configure(m_impl->window.graphic_ctx, {width, height}, format);
	vk::ClearColorValue clear {};
	clear.float32[3] = opaque ? 1.0f : 0.0f;
	if (producer != nullptr) {
		EXIT_IF(producer->IsInvalid());
		frame->Clear(*producer, clear);
	} else {
		Common::LockGuard lock(m_impl->present_mutex);
		auto& command = m_impl->present_scheduler.BeginCommand();
		frame->Clear(command, clear);
		frame->present_tick = m_impl->swapchain.SubmitPrepared(m_impl->present_scheduler);
	}
	return *frame;
}

bool Presenter::PresentLastFrame() {
	Common::LockGuard lock(m_impl->present_mutex);
	if (m_impl->layers[0].frame == nullptr && m_impl->layers[1].frame == nullptr) {
		return false;
	}
	m_impl->Present();
	return true;
}

bool Presenter::IsGuestPaused() const noexcept {
	return m_impl->window.loop.paused.load(std::memory_order_acquire);
}

bool Presenter::IsHdrSupported() const noexcept {
	return m_impl->swapchain.IsHdrSupported();
}

bool Presenter::NeedsSystemOverlayRefresh() const noexcept {
	const auto visual = GetSystemOverlayVisualState();
	return visual.active ||
	       visual.revision != m_impl->presented_overlay_revision.load(std::memory_order_acquire);
}

RenderContext& Presenter::Renderer() const noexcept {
	return m_impl->renderer;
}

void Presenter::Present(Frame& frame) {
	const Layer layer {&frame, 0, false};
	Present(std::span(&layer, 1));
}

void Presenter::Present(std::span<const Layer> layers) {
	Common::LockGuard lock(m_impl->present_mutex);
	for (const auto& layer: layers) {
		EXIT_IF(layer.bus < 0 || layer.bus >= static_cast<int>(m_impl->layers.size()));
		m_impl->frames.ValidateForPresent(layer.frame);
		auto& previous = m_impl->layers[layer.bus];
		if (previous.frame != nullptr) {
			m_impl->frames.Release(previous.frame);
		}
		previous = layer;
		if (layer.bus == 0 && layer.frame != nullptr && !layer.frame->blank) {
			RecordGuestFlip(layer.frame->render_width, layer.frame->render_height);
		}
	}
	m_impl->Present();
}

void Presenter::ClearLayer(int bus) {
	if (static_cast<size_t>(bus) >= m_impl->layers.size()) {
		return;
	}
	Common::LockGuard lock(m_impl->present_mutex);
	auto& layer = m_impl->layers[bus];
	if (layer.frame != nullptr) {
		m_impl->frames.Release(layer.frame);
		layer = {};
	}
}

void Presenter::Impl::Present() {
	KYTY_PROFILER_FUNCTION();

	const auto overlay_visual = GetSystemOverlayVisualState();
	// Keep black/blank flips in the current color space; only real main-bus frames switch it.
	const auto* main_frame = layers[0].frame;
	const bool hdr_changed = main_frame != nullptr && !main_frame->blank &&
	                         swapchain.SetHdr(main_frame->hdr);
	// Some window systems keep presenting an old swapchain after a resize.
	if (hdr_changed || swapchain.NeedsResize()) {
		RecoverSwapchain(Swapchain::Status::Recreate);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		auto status = swapchain.AcquireNextImage(present_scheduler);
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}
		// present_mutex owns the prepared frames and this scheduler. Only queue submission
		// is shared with rendering, and it has its own queue_mutex.
		auto&      command = present_scheduler.BeginCommand();
		const bool draw_system_overlay =
		    (overlay_visual.active || g_performance_hud.load(std::memory_order_relaxed)) &&
		    swapchain.PrepareSystemOverlay();
		swapchain.RecordPresentCommands(command, layers[0].frame, layers[1],
		                                draw_system_overlay);
		const auto tick = swapchain.Submit(present_scheduler);
		for (const auto& layer: layers) {
			if (layer.frame != nullptr) {
				layer.frame->present_tick = tick;
			}
		}
		status = swapchain.Present();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}
		swapchain.FinishProbeSample(present_scheduler, tick);

		presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
		window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	PRESENT_PROBE_LOG("Vulkan presentation retry exhausted; dropping frame\n");
}

void Presenter::Discard(Frame& frame) {
	m_impl->frames.Release(&frame);
}

WindowContext::WindowContext() = default;

} // namespace Libs::Graphics
