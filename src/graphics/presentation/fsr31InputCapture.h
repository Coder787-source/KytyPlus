#pragma once
#include "graphics/presentation/fsr31Upscaler.h"
#include "graphics/presentation/fsr31GuestMailbox.h"
#include <array>
#include <optional>

namespace Libs::Graphics {
class TextureCache;
struct ImageInfo;
class Fsr31InputCapture final {
public:
    Fsr31InputCapture();
    ~Fsr31InputCapture();
    Fsr31InputCapture(const Fsr31InputCapture&) = delete;
    Fsr31InputCapture& operator=(const Fsr31InputCapture&) = delete;
    std::optional<Fsr31FrameInputs> Capture(CommandBuffer& command, TextureCache& cache,
                                            const ImageInfo& video_out,
                                            const KytyFsr31Guest::Mailbox* host = nullptr);
    [[nodiscard]] bool Enabled() const noexcept { return !m_disabled && (m_address != 0 || m_host_enabled); }
    void Disable() noexcept { m_disabled = true; }
private:
    GraphicContext* m_graphics = nullptr;
    vk::Device m_device = nullptr;
    vk::Semaphore m_semaphore = nullptr;
    uint64_t m_tick = 0, m_last_sequence = 0, m_address = 0;
    bool m_disabled = false, m_host_enabled = false;
    std::array<VulkanImage, 7> m_images;
};
} // namespace Libs::Graphics
