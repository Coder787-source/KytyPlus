#pragma once

#include "graphics/host_gpu/graphicContext.h"
#include <memory>

namespace Libs::Graphics {
class CommandBuffer;

// Supplied only by a renderer/guest SDK hook which knows the actual scene inputs.
// The resources must belong to the same Vulkan device, be single-mip, single-layer,
// single-sample 2D images, and stay alive until the producer submission retires.
// Inputs must be in SHADER_READ_ONLY_OPTIMAL; output must be in GENERAL.
// No guessed motion, dummy depth, or post-HUD color may be passed here.
struct Fsr31FrameInputs {
    const VulkanImage* color = nullptr;
    const VulkanImage* depth = nullptr;
    const VulkanImage* motion = nullptr;
    const VulkanImage* exposure = nullptr;
    const VulkanImage* reactive = nullptr;
    const VulkanImage* composition = nullptr;
    VulkanImage* output = nullptr;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float motion_scale_x = 0.0f;
    float motion_scale_y = 0.0f;
    float frame_time_ms = 0.0f;
    float pre_exposure = 0.0f;
    float camera_near = 0.0f;
    float camera_far = 0.0f;
    float vertical_fov = 0.0f;
    float meters_per_unit = 0.0f;
    bool hdr = false;
    bool reverse_depth = false;
    bool motion_contains_jitter = false;
    bool reset_history = false;
    bool verified = false; // explicit opt-in from a producer with real metadata
};

class Fsr31Upscaler final {
public:
    Fsr31Upscaler();
    ~Fsr31Upscaler();
    Fsr31Upscaler(const Fsr31Upscaler&) = delete;
    Fsr31Upscaler& operator=(const Fsr31Upscaler&) = delete;

    // On Unavailable no SDK commands were recorded; spatial/blit fallback is safe.
    // On DispatchError the caller must retire the producer command and its resources;
    // the original video-out image must be separate from the temporal resources.
    enum class Result { Unavailable, Success, DispatchError };
    Result Dispatch(CommandBuffer& producer, const Fsr31FrameInputs& inputs, float sharpness);
    bool CanAttempt();
    void InvalidateHistory() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Libs::Graphics
