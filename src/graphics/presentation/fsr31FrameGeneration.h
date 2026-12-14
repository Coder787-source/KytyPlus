#pragma once
#include "graphics/host_gpu/graphicContext.h"
#include <memory>
namespace Libs::Graphics {
class CommandBuffer;
bool FrameGenerationRequested() noexcept;
bool FrameGenerationLowCadence() noexcept;
void ToggleFrameGeneration();
class Fsr31FrameGeneration final {
public:
    Fsr31FrameGeneration();
    ~Fsr31FrameGeneration();
    Fsr31FrameGeneration(const Fsr31FrameGeneration&) = delete;
    Fsr31FrameGeneration& operator=(const Fsr31FrameGeneration&) = delete;
    enum class Result { Unavailable, Primed, Generated, Failed };
    // Caller retires previous GPU use and submits even on Failed.
    Result Generate(CommandBuffer&, VulkanImage& source, VulkanImage& output, vk::Extent2D);
    // Called exactly once for each new eligible main frame, before recording
    // or waiting on GPU work. False means native presentation only.
    bool ShouldProcessFrame();
    void Invalidate() noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
}