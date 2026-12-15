#pragma once

#include "graphics/guest_gpu/pssr.h"
#include "graphics/presentation/fsr31Upscaler.h"

#include <array>
#include <chrono>
#include <cmath>

namespace Libs::Graphics {

// The guest supplies pixel offsets and scales for the active render rectangle.
// Do not infer velocity or jitter from the order or dimensions of render targets.
inline bool FsrPssrMetadataValid(const Pssr::Request& r, uint32_t width, uint32_t height) {
	if (!r.context || (r.flags & Pssr::kSpatialOnly) || !r.width || !r.height ||
	    r.width > width || r.height > height || !std::isfinite(r.pre_exposure) ||
	    r.pre_exposure <= 0.0f) return false;
	for (unsigned i = 0; i < 2; ++i) {
		if (!std::isfinite(r.jitter[i]) || std::abs(r.jitter[i]) > 1.0f ||
		    !std::isfinite(r.motion_scale[i]) || r.motion_scale[i] == 0.0f) return false;
	}
	return true;
}

inline bool FsrPssrRegionFits(const Pssr::Request& r, uint32_t width, uint32_t height) {
	return r.x <= width && r.y <= height && r.width <= width - r.x && r.height <= height - r.y;
}

inline Fsr31FrameInputs FsrPssrParameters(const Pssr::Request& r, float elapsed_ms, bool discontinuity) {
	Fsr31FrameInputs in {};
	in.jitter_x = r.jitter[0];
	in.jitter_y = r.jitter[1];
	in.motion_scale_x = r.motion_scale[0];
	in.motion_scale_y = r.motion_scale[1];
	in.reverse_depth = (r.flags & Pssr::kReverseDepth) != 0;
	in.pre_exposure = r.pre_exposure;
	in.hdr = true;
	// libPsml does not carry projection planes, vertical FOV or scene unit scale.
	in.camera_near = 0.1f;
	in.camera_far = 1000.0f;
	in.vertical_fov = 1.04719755f;
	in.meters_per_unit = 1.0f;
	in.reset_history = discontinuity || (r.flags & Pssr::kReset) || !std::isfinite(elapsed_ms) ||
	                   elapsed_ms <= 0.0f || elapsed_ms > 500.0f;
	in.frame_time_ms = in.reset_history ? 1000.0f / 60.0f : elapsed_ms;
	return in;
}

class Fsr31Pssr final {
public:
	explicit Fsr31Pssr(GraphicContext& graphics): m_graphics(graphics) {}
	~Fsr31Pssr();
	bool Available();
	void Invalidate() { m_upscaler.InvalidateHistory(); }
	// The caller transitions all three views to GENERAL for sampled reads.
	vk::ImageView Run(CommandBuffer& buffer, const Pssr::Request& request,
	                  const std::array<vk::ImageView, 3>& views, uint32_t width, uint32_t height);
private:
	bool CreatePipeline();
	bool Prepare(uint32_t index, uint32_t width, uint32_t height, vk::Format format);
	void Transition(vk::CommandBuffer cmd, unsigned index, vk::ImageLayout layout,
	                vk::AccessFlags2 access);
	GraphicContext& m_graphics;
	vk::DescriptorSetLayout m_set = nullptr;
	vk::PipelineLayout m_layout = nullptr;
	vk::Pipeline m_pipeline = nullptr;
	std::array<VulkanImage, 4> m_images {};
	std::array<vk::ImageView, 4> m_views {};
	bool m_disabled = false;
	uint64_t m_tick = 0;
	uint64_t m_owner = 0;
	std::chrono::steady_clock::time_point m_last {};
	Fsr31Upscaler m_upscaler;
};
} // namespace Libs::Graphics
