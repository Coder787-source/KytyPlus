#include "common/assert.h"
#include "common/logging/log.h"
#include "gpu_blit_shaders/gpu_pssr_linear_spv.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/presentation/fsr31Pssr.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/dlss.h"
#include "graphics/host_gpu/renderer/image/image.h"
#include "graphics/host_gpu/renderer/pipeline/descriptors.h"
#include "graphics/host_gpu/renderer/pipeline/shaderResourceBarrier.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderBindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <optional>
#include <vector>

// Experimental Pro mode (--trinity): the host pass of libPsml's PSSR request (R_PSSR), ported from
// upstream 651ef73a0 (renderPssr.cpp, gpu_pssr_linear.comp). Upstream's PSSR is a bilinear upscale
// of the request's active input rectangle into the output image, not Sony's network; so is this.
// With a DLSS model folder (--dlss, NVIDIA only) a request with depth and motion vectors is
// upscaled by DLSS first. FSR 3.1 can consume the same guest inputs if requested. The
// existing resolve pass handles the final output mapping or the original linear fallback.
// Differences from upstream: it records through our CommandBuffer (batched transitions, the
// recorder-aware bind/push/dispatch calls; DLSS records into the native handle) and holds its
// pipeline and DLSS contexts in PssrState; a request the pass cannot run (formats, tiling, sizes,
// overlap) is logged and skipped instead of stopping the emulator. Only reachable in Pro mode: the
// packet is never produced otherwise.

namespace Libs::Graphics {
namespace {

struct PssrParameters {
	uint32_t input_size[2];
	uint32_t output_size[2];
	uint32_t output_channels[4];
};

// Both native upscalers can record internal stages outside the guest barrier tracker.
void TemporalMemoryBarrier(vk::CommandBuffer command) {
	const vk::MemoryBarrier2 barrier {.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
	                                  .dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands,
	                                  .dstAccessMask = vk::AccessFlagBits2::eMemoryRead |
	                                                   vk::AccessFlagBits2::eMemoryWrite};
	command.pipelineBarrier2(
	    vk::DependencyInfo {.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
}

bool Is2dColor(const ShaderTextureResource& descriptor) {
	return !descriptor.IsNull() &&
	       (descriptor.Type() == Prospero::ImageType::kColor2D ||
	        descriptor.Type() == Prospero::ImageType::kColor2DArray) &&
	       descriptor.TileMode() != Prospero::TileMode::kDepth;
}

// A request the pass skips: logged for its first occurrences.
void SkipRequest(const char* reason, const Pssr::Request& request) {
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16u) {
		LOGF("PSSR: request %ux%u skipped: %s (input T# %08x %08x %08x %08x, output T# %08x %08x "
		     "%08x %08x)\n",
		     request.width, request.height, reason, request.input[0], request.input[1],
		     request.input[2], request.input[3], request.output[0], request.output[1],
		     request.output[2], request.output[3]);
	}
}

} // namespace

struct RenderExecutor::PssrState {
	Fsr31Pssr fsr;
	bool temporal_output = false;
	explicit PssrState(GraphicContext& graphics): fsr(graphics), device(graphics.device) {
		const std::array bindings {
		    vk::DescriptorSetLayoutBinding {0, vk::DescriptorType::eSampledImage, 1,
		                                    vk::ShaderStageFlagBits::eCompute},
		    vk::DescriptorSetLayoutBinding {1, vk::DescriptorType::eStorageImage, 1,
		                                    vk::ShaderStageFlagBits::eCompute}};
		vk::DescriptorSetLayoutCreateInfo descriptor_info {};
		descriptor_info.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		descriptor_info.bindingCount = static_cast<uint32_t>(bindings.size());
		descriptor_info.pBindings    = bindings.data();
		RequireVulkanSuccess(device.createDescriptorSetLayout(&descriptor_info, nullptr,
		                                                      &descriptor_layout),
		                     "create PSSR descriptor layout");
		const vk::PushConstantRange push {vk::ShaderStageFlagBits::eCompute, 0,
		                                  sizeof(PssrParameters)};
		vk::PipelineLayoutCreateInfo layout_info {};
		layout_info.setLayoutCount         = 1;
		layout_info.pSetLayouts            = &descriptor_layout;
		layout_info.pushConstantRangeCount = 1;
		layout_info.pPushConstantRanges    = &push;
		RequireVulkanSuccess(device.createPipelineLayout(&layout_info, nullptr, &pipeline_layout),
		                     "create PSSR pipeline layout");
		pipeline = CreateComputePipeline(device, GPU_PSSR_LINEAR_SPV, pipeline_layout,
		                                 "create PSSR pipeline");
	}
	~PssrState() {
		for (const auto& context: dlss_contexts) {
			if (context.feature != nullptr) {
				Dlss::ReleaseFeature(context.feature);
			}
		}
		device.destroyPipeline(pipeline, nullptr);
		device.destroyPipelineLayout(pipeline_layout, nullptr);
		device.destroyDescriptorSetLayout(descriptor_layout, nullptr);
	}
	PssrState(const PssrState&)            = delete;
	PssrState& operator=(const PssrState&) = delete;

	vk::Device              device;
	vk::DescriptorSetLayout descriptor_layout = nullptr;
	vk::PipelineLayout      pipeline_layout   = nullptr;
	vk::Pipeline            pipeline          = nullptr;

	// One DLSS feature per PSSR context (the owner of the history); a library has at most four.
	struct DlssContext {
		uint64_t       context;
		Dlss::Creation creation;
		Dlss::Feature* feature;
	};
	std::vector<DlssContext> dlss_contexts;

	// Upstream RenderExecutor::Upscale (782a85c62): records DLSS for the request into command;
	// false when DLSS cannot take it (the linear pass runs instead).
	bool Upscale(CommandScheduler& scheduler, vk::CommandBuffer command,
	             const Pssr::Request& request, Dlss::Inputs& inputs) {
		const auto release = [&](Dlss::Feature* feature) {
			if (feature != nullptr) {
				scheduler.DeferOperation([feature] { Dlss::ReleaseFeature(feature); });
			}
		};
		auto context = std::ranges::find(dlss_contexts, request.context, &DlssContext::context);
		bool reset   = (request.flags & Pssr::kReset) != 0;
		if (context == dlss_contexts.end() || !Dlss::Takes(context->creation, request, inputs)) {
			// A render size no quality mode takes scales linearly.
			const auto creation = Dlss::Choose(*Dlss::Capabilities(), request, inputs);
			if (!creation) {
				return false;
			}
			if (context != dlss_contexts.end()) {
				release(context->feature);
			} else {
				if (dlss_contexts.size() == 4) {
					release(dlss_contexts.front().feature);
					dlss_contexts.erase(dlss_contexts.begin());
				}
				context = dlss_contexts.insert(dlss_contexts.end(), {request.context, {}, nullptr});
			}
			context->creation = *creation;
			context->feature  = Dlss::CreateFeature(command, *creation);
			reset             = true;
		}
		if (context->feature == nullptr) {
			return false;
		}
		TemporalMemoryBarrier(command);
		if (!Dlss::Evaluate(command, context->feature, request, inputs, reset)) {
			release(context->feature);
			context->feature = nullptr;
			return false;
		}
		TemporalMemoryBarrier(command);
		return true;
	}
};

bool RenderExecutor::ConsumePssrUpscale() {
	if (!m_pssr) return false;
	const bool active = m_pssr->temporal_output;
	m_pssr->temporal_output = false;
	if (!active) m_pssr->fsr.Invalidate();
	return active;
}

void RenderExecutor::ProcessPssr(CommandBuffer& buffer, const Pssr::Request& request) {
	EXIT_IF(buffer.IsInvalid());
	m_context.GetCommandScheduler().PopReadyOperations();
	RenderLockGuard lock(m_context.GetMutex());
	// Like a dispatch, the pass ends the run of the draws before it (drawPrep/drawRun.h).
	BeginDrawRun();
	ShaderTextureResource input_descriptor {};
	ShaderTextureResource output_descriptor {};
	std::copy_n(request.input, 8, input_descriptor.fields);
	std::copy_n(request.output, 8, output_descriptor.fields);
	if (!Is2dColor(input_descriptor) || !Is2dColor(output_descriptor) ||
	    !Pssr::IsColorFormat(input_descriptor.Format()) ||
	    output_descriptor.Format() != Prospero::BufferFormat::k11_11_10Float ||
	    output_descriptor.TileMode() != Prospero::TileMode::kStandard256B ||
	    output_descriptor.BaseLevel() != 0 || output_descriptor.LastLevel() != 0 ||
	    output_descriptor.MaxMip() != 0 || output_descriptor.BaseArray5() != 0 ||
	    output_descriptor.Depth() != 0 || request.width == 0 || request.height == 0) {
		SkipRequest("unsupported input or output descriptor", request);
		return;
	}
	const auto input_width =
	    std::max(1u, (input_descriptor.Width5() + 1u) >> input_descriptor.BaseLevel());
	const auto input_height =
	    std::max(1u, (input_descriptor.Height5() + 1u) >> input_descriptor.BaseLevel());
	if (request.width > input_width || request.height > input_height) {
		SkipRequest("active rectangle larger than the input", request);
		return;
	}
	PssrParameters parameters {
	    {request.width, request.height},
	    {output_descriptor.Width5() + 1u, output_descriptor.Height5() + 1u},
	    {4, 4, 4, 4}};
	// The output channel c stores the colour component its descriptor swizzle reads it from.
	for (uint32_t component = 0; component < 3; ++component) {
		for (uint32_t source = 0; source < 4; ++source) {
			if (GetDstSel(output_descriptor.DstSelXYZW(), source) == 4u + component) {
				parameters.output_channels[component] = source;
				break;
			}
		}
	}
	const auto resolve = [&](const uint32_t* words, bool output) {
		ShaderRecompiler::IR::ImageResource resource {};
		resource.resource_class = output ? ShaderRecompiler::IR::ImageResourceClass::Storage
		                                 : ShaderRecompiler::IR::ImageResourceClass::Sampled;
		resource.numeric_class  = Prospero::TextureNumericClass::Float;
		resource.dimension      = ShaderRecompiler::Decoder::ImageDimension::Dim2D;
		resource.read           = !output;
		resource.written        = output;
		ShaderRecompiler::IR::DescriptorValue value {};
		std::copy_n(words, 8, value.dwords.begin());
		value.dword_count = 8;
		auto binding      = ResolveTexture(resource, value);
		binding.desc.view_info.level_count = 1;
		binding.desc.view_info.min_lod     = 0;
		return binding;
	};
	auto& cache  = m_context.GetTextureCache();
	auto  input  = resolve(request.input, false);
	BindImage(input.image_id, false);
	auto output = resolve(request.output, true);
	BindImage(output.image_id, true);
	if (input.desc.info.data.address < output.desc.info.data.End() &&
	    output.desc.info.data.address < input.desc.info.data.End()) {
		ResetBindings();
		SkipRequest("input and output memory overlap", request);
		return;
	}
	if (m_pssr == nullptr) {
		m_pssr = std::make_shared<PssrState>(m_context.GetGraphics());
	}
	auto& pass = *m_pssr;
	const bool temporal = Dlss::Accepts(request);
	const bool use_dlss = temporal && Dlss::Capabilities() != nullptr &&
	                      parameters.output_channels[0] == 0 && parameters.output_channels[1] == 1 &&
	                      parameters.output_channels[2] == 2;
	const bool use_fsr = temporal && FsrPssrMetadataValid(request, parameters.output_size[0],
	                                                     parameters.output_size[1]) && pass.fsr.Available();
	// Both backends reuse the same guest descriptors. FSR computes exposure from scene color.
	const std::array<const uint32_t*, 3> temporal_words {request.depth, request.motion, request.exposure};
	std::array<std::optional<TextureBinding>, 3> temporal_bindings;
	if (use_dlss || use_fsr) {
		for (size_t i = 0; i < (use_dlss ? temporal_words.size() : 2u); ++i) {
			ShaderTextureResource descriptor {};
			std::copy_n(temporal_words[i], 8, descriptor.fields);
			if (!descriptor.IsNull()) {
				temporal_bindings[i] = resolve(temporal_words[i], false);
				BindImage(temporal_bindings[i]->image_id, false);
			}
		}
	}
	// Resolving the output may have dropped or rebuilt the input's image (and the reverse for a
	// rediscovered binding): such a binding is resolved again before its view is acquired.
	const auto acquire = [&](TextureBinding& binding, const uint32_t* words, bool storage) {
		auto& previous = cache.GetImage(binding.image_id);
		if (!previous.registered || previous.binding.needs_rebind) {
			previous.binding = {};
			binding          = resolve(words, storage);
			BindImage(binding.image_id, storage);
		}
		binding.image_view = cache.FindTexture(binding.image_id, binding.desc);
	};
	for (size_t i = 0; i < temporal_words.size(); ++i) {
		if (temporal_bindings[i]) {
			acquire(*temporal_bindings[i], temporal_words[i], false);
		}
	}
	acquire(input, request.input, false);
	acquire(output, request.output, true);
	auto&       source           = cache.GetImage(input.image_id);
	auto&       destination      = cache.GetImage(output.image_id);
	const auto& source_view      = input.desc.view_info;
	const auto& destination_view = output.desc.view_info;
	if (source.info.IsDepth() || destination.info.IsDepth() || source.info.samples != 1 ||
	    destination.info.samples != 1 || input.image_view == nullptr ||
	    output.image_view == nullptr ||
	    (input.image_id == output.image_id && source_view.base_level == destination_view.base_level &&
	     source_view.base_layer == destination_view.base_layer)) {
		ResetBindings();
		SkipRequest("depth, multisampled or self-overlapping images", request);
		return;
	}
	buffer.EndRendering();
	vk::ImageView resolved = input.image_view;
	bool captured = false;
	// Transitions are batched (recorded before the dispatch below, Sink()).
	const auto identity = buffer.Identity();
	source.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
	               ImageSubresourceRange {source_view.base_level, 1, source_view.base_layer, 1},
	               identity, true);
	destination.Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite,
	                    ImageSubresourceRange {destination_view.base_level, 1,
	                                           destination_view.base_layer, 1},
	                    identity, true);
	const auto valid_binding = [&](const TextureBinding& binding) {
		const auto& image = cache.GetImage(binding.image_id);
		const auto& view = binding.desc.view_info;
		const auto& data = binding.desc.info.data;
		const auto& out = output.desc.info.data;
		return binding.image_view && image.registered && !image.binding.needs_rebind &&
		       image.backing.image && image.backing.image != destination.backing.image &&
		       image.info.samples == 1 && view.type == vk::ImageViewType::e2D &&
		       view.base_level < image.backing.mip_levels && view.base_layer < image.backing.layers &&
		       (data.End() <= out.address || out.End() <= data.address);
	};
	if (temporal_bindings[0] && temporal_bindings[1] && valid_binding(*temporal_bindings[0]) &&
	    valid_binding(*temporal_bindings[1]) && (!temporal_bindings[2] || valid_binding(*temporal_bindings[2]))) {
		const auto range = [](const ImageViewInfo& view) {
			return ImageSubresourceRange {view.base_level, 1, view.base_layer, 1};
		};
		for (const auto& binding: temporal_bindings) {
			if (binding) {
				cache.GetImage(binding->image_id)
				    .Transit(vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderRead,
				             range(binding->desc.view_info), identity, true);
			}
		}
		if (use_dlss) {
			const auto resource = [&](const TextureBinding& binding, bool write) {
				const auto& image  = cache.GetImage(binding.image_id);
				const auto& view   = binding.desc.view_info;
				const auto  width  = std::max(binding.desc.info.extent.width >> view.base_level, 1u);
				const auto  height = std::max(binding.desc.info.extent.height >> view.base_level, 1u);
				// DLSS takes a depth image in its backing format and depth aspect.
				const bool depth  = image.info.IsDepth();
				const auto aspect = depth ? vk::ImageAspectFlagBits::eDepth : view.aspect;
				return Dlss::Resource {
				    .view       = static_cast<VkImageView>(binding.image_view),
				    .image      = static_cast<VkImage>(image.backing.image),
				    .range      = {static_cast<VkImageAspectFlags>(aspect), view.base_level, 1,
				                   view.base_layer, 1},
				    .format     = static_cast<VkFormat>(depth ? image.backing.format : view.format),
				    .width      = width,
				    .height     = height,
				    .type       = 0,
				    .read_write = static_cast<uint8_t>(write ? 1 : 0)};
			};
			auto exposure = temporal_bindings[2] ? resource(*temporal_bindings[2], false) : Dlss::Resource {};
			Dlss::Inputs inputs {resource(input, false), resource(*temporal_bindings[0], false),
			                     resource(*temporal_bindings[1], false),
			                     temporal_bindings[2] ? &exposure : nullptr, resource(output, true)};
			// The native handle records the batched transitions first (Handle()).
			if (pass.Upscale(m_context.GetCommandScheduler(), buffer.Handle(), request, inputs)) {
				pass.fsr.Invalidate();
				pass.temporal_output = true;
				ResetBindings();
				static std::atomic<uint32_t> logged {0};
				if (logged.fetch_add(1, std::memory_order_relaxed) < 4u) {
					LOGF("PSSR: DLSS upscale %ux%u -> %ux%u\n", request.width, request.height,
					     parameters.output_size[0], parameters.output_size[1]);
				}
				return;
			}
		}
		const auto fits = [&](const TextureBinding& binding) {
			const auto& backing = cache.GetImage(binding.image_id).backing;
			const auto level = binding.desc.view_info.base_level;
			return level < 32 && FsrPssrRegionFits(request, std::max(1u, backing.extent.width >> level),
			                                       std::max(1u, backing.extent.height >> level));
		};
		const auto& depth = *temporal_bindings[0];
		const auto& motion = *temporal_bindings[1];
		const auto df = depth.desc.view_info.format;
		const auto mf = motion.desc.view_info.format;
		const bool depth_ok = df == vk::Format::eR32Sfloat || df == vk::Format::eD32Sfloat ||
		                      df == vk::Format::eD32SfloatS8Uint || df == vk::Format::eR16Unorm;
		const bool motion_ok = mf == vk::Format::eR16G16Sfloat || mf == vk::Format::eR32G32Sfloat ||
		                       mf == vk::Format::eR16G16Snorm || mf == vk::Format::eR16G16B16A16Sfloat;
		if (use_fsr && depth_ok && motion_ok && valid_binding(input) && fits(input) && fits(depth) &&
		    fits(motion) && depth.image_id != motion.image_id && depth.image_id != input.image_id &&
		    motion.image_id != input.image_id) {
			TemporalMemoryBarrier(buffer.Handle());
			const auto result = pass.fsr.Run(buffer, request,
			    {input.image_view, depth.image_view, motion.image_view},
			    parameters.output_size[0], parameters.output_size[1]);
			TemporalMemoryBarrier(buffer.Handle());
			if (result) {
				resolved = result;
				captured = true;
				pass.temporal_output = true;
				parameters.input_size[0] = parameters.output_size[0];
				parameters.input_size[1] = parameters.output_size[1];
			}
		}
	}
	if (!captured) {
		pass.fsr.Invalidate();
		if (use_fsr) {
			static std::atomic_flag reported = ATOMIC_FLAG_INIT;
			if (!reported.test_and_set()) {
				Log::WriteToConsoleAndLog(fmt::format(
				    "FSR 3.1: PSSR capture skipped for {}x{} at ({}, {}). Using linear resolve.\n",
				    request.width, request.height, request.x, request.y));
			}
		}
	}
	buffer.BeginEmission();
	const std::array images {
	    vk::DescriptorImageInfo {nullptr, resolved, vk::ImageLayout::eGeneral},
	    vk::DescriptorImageInfo {nullptr, output.image_view, vk::ImageLayout::eGeneral}};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	for (uint32_t i = 0; i < writes.size(); ++i) {
		writes[i].dstBinding      = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType =
		    i == 0 ? vk::DescriptorType::eSampledImage : vk::DescriptorType::eStorageImage;
		writes[i].pImageInfo = &images[i];
	}
	ShaderWriteHazardBarrier(buffer, vk::PipelineStageFlagBits::eComputeShader);
	buffer.BindPipeline(vk::PipelineBindPoint::eCompute, pass.pipeline);
	(void)buffer.PushDescriptors(vk::PipelineBindPoint::eCompute, pass.pipeline_layout, 0,
	                             static_cast<uint32_t>(writes.size()), writes.data());
	buffer.PushConstants(pass.pipeline_layout, vk::ShaderStageFlagBits::eCompute,
	                     sizeof(parameters), &parameters);
	buffer.Sink().dispatch((parameters.output_size[0] + 7) / 8, (parameters.output_size[1] + 7) / 8,
	                       1);
	ShaderAccessBarrier(buffer, vk::PipelineStageFlagBits::eComputeShader);
	ResetBindings();
	if (captured) {
		static std::atomic_flag logged = ATOMIC_FLAG_INIT;
		if (!logged.test_and_set()) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "FSR 3.1 temporal dispatch active (PSSR): {}x{} -> {}x{}, jitter ({}, {}), motion scale ({}, {}).\n",
			    request.width, request.height, parameters.output_size[0], parameters.output_size[1],
			    request.jitter[0], request.jitter[1], request.motion_scale[0], request.motion_scale[1]));
		}
		return;
	}
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 4u) {
		LOGF("PSSR: linear upscale %ux%u -> %ux%u (input 0x%010" PRIx64 ", output 0x%010" PRIx64
		     ")\n",
		     request.width, request.height, parameters.output_size[0], parameters.output_size[1],
		     input_descriptor.Base40(), output_descriptor.Base40());
	}
}

} // namespace Libs::Graphics
