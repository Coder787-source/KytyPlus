#include "graphics/presentation/fsr31InputCapture.h"
#include "graphics/presentation/fsr31GuestMailbox.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "kernel/memory.h"
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace Libs::Graphics {
namespace {
using namespace KytyFsr31Guest;
#if defined(KYTY_HAS_FSR31)
vk::Format NativeFormat(Format f) {
    switch (f) {
    case Format::Rgba8: return vk::Format::eR8G8B8A8Unorm;
    case Format::Rgba16Float: return vk::Format::eR16G16B16A16Sfloat;
    case Format::R32Float: return vk::Format::eR32Sfloat;
    case Format::D32Float: return vk::Format::eD32Sfloat;
    case Format::Rg16Float: case Format::Rg16Exposure: return vk::Format::eR16G16Sfloat;
    case Format::Rg32Float: case Format::Rg32Exposure: return vk::Format::eR32G32Sfloat;
    case Format::R8Mask: return vk::Format::eR8Unorm;
    default: return vk::Format::eUndefined;
    }
}
bool ValidResource(const Resource& r) {
    return r.reserved == 0 && GuestRange{r.address, r.bytes}.Valid() && NativeFormat(r.format) != vk::Format::eUndefined;
}
bool Absent(const Resource& r) { return !r.address && !r.bytes && r.format == Format::None && !r.reserved; }
bool Valid(const Mailbox& m, const ImageInfo& video, uint32_t limit) {
    if (m.magic != Magic || m.version != Version || !m.begin || (m.begin & 1) || m.begin != m.end ||
        m.video_out_address != video.data.address || m.reserved || (m.flags & ~7u) ||
        !m.render_width || !m.render_height || m.render_width > limit || m.render_height > limit ||
        m.output_width < m.render_width || m.output_height < m.render_height ||
        m.output_width > limit || m.output_height > limit ||
        !ValidResource(m.color) || !ValidResource(m.depth) || !ValidResource(m.motion)) return false;
    if ((m.color.format != Format::Rgba8) ||
        (m.depth.format != Format::R32Float && m.depth.format != Format::D32Float) ||
        (m.motion.format != Format::Rg16Float && m.motion.format != Format::Rg32Float)) return false;
    if (!Absent(m.exposure) && (!ValidResource(m.exposure) ||
        (m.exposure.format != Format::Rg16Exposure && m.exposure.format != Format::Rg32Exposure))) return false;
    for (const auto* r : {&m.reactive, &m.composition})
        if (!Absent(*r) && (!ValidResource(*r) || r->format != Format::R8Mask)) return false;
    for (float v : {m.jitter_x, m.jitter_y, m.motion_scale_x, m.motion_scale_y, m.frame_time_ms,
                    m.pre_exposure, m.camera_near, m.camera_far, m.vertical_fov, m.meters_per_unit})
        if (!std::isfinite(v)) return false;
    return std::abs(m.jitter_x) <= 1 && std::abs(m.jitter_y) <= 1 &&
        m.motion_scale_x != 0 && m.motion_scale_y != 0 && m.frame_time_ms > 0 &&
        m.pre_exposure > 0 && m.camera_near > 0 && m.camera_far > m.camera_near &&
        m.vertical_fov > 0 && m.vertical_fov < 3.141593f && m.meters_per_unit > 0;
}
bool Ensure(GraphicContext& gfx, VulkanImage& image, vk::Format format, uint32_t w, uint32_t h,
            vk::ImageUsageFlags usage) {
    if (image.image && image.format == format && image.extent.width == w && image.extent.height == h && image.usage == usage) return true;
    if (image.image) gfx.DeleteImage(image);
    vk::ImageFormatProperties properties {};
    if (gfx.GetImageFormatProperties(format, vk::ImageType::e2D, vk::ImageTiling::eOptimal,
                                    usage, {}, &properties) != vk::Result::eSuccess ||
        w > properties.maxExtent.width || h > properties.maxExtent.height) return false;
    vk::ImageCreateInfo info {};
    info.imageType = vk::ImageType::e2D; info.format = format; info.extent = {w,h,1};
    info.mipLevels = 1; info.arrayLayers = 1; info.samples = vk::SampleCountFlagBits::e1;
    info.tiling = vk::ImageTiling::eOptimal; info.usage = usage;
    info.sharingMode = vk::SharingMode::eExclusive; info.initialLayout = vk::ImageLayout::eUndefined;
    return gfx.CreateImage(info, image);
}
void PrepareOutput(vk::CommandBuffer cmd, VulkanImage& image) {
    vk::ImageMemoryBarrier2 b {};
    b.srcStageMask = image.state.pl_stage; b.srcAccessMask = image.state.access_mask;
    b.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
    b.dstAccessMask = vk::AccessFlagBits2::eShaderRead | vk::AccessFlagBits2::eShaderWrite;
    b.oldLayout = image.state.layout; b.newLayout = vk::ImageLayout::eGeneral;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image.image; b.subresourceRange = {vk::ImageAspectFlagBits::eColor,0,1,0,1};
    vk::DependencyInfo d {}; d.imageMemoryBarrierCount = 1; d.pImageMemoryBarriers = &b;
    cmd.pipelineBarrier2(d);
    image.state = {b.dstStageMask,b.dstAccessMask,b.newLayout};
    image.subresource_states.clear();
}
#endif
} // namespace
Fsr31InputCapture::Fsr31InputCapture() {
#if defined(KYTY_HAS_FSR31)
    m_host_enabled = std::getenv("KYTY_FSR31_TITLE_PROFILE") != nullptr;
    const char* env = std::getenv("KYTY_FSR31_MAILBOX");
    if (!env || !*env || *env == '-') return;
    char* end = nullptr; errno = 0;
    const auto address = std::strtoull(env, &end, 0);
    if (!errno && end && !*end && address && address % alignof(Mailbox) == 0 &&
        GuestRange{address, sizeof(Mailbox)}.Valid()) m_address = address;
#endif
}
Fsr31InputCapture::~Fsr31InputCapture() {
    if (m_graphics && m_device && m_graphics->device == m_device) {
        Common::LockGuard lock(m_graphics->queue_mutex);
        (void)m_device.waitIdle();
        for (auto& image : m_images) if (image.image) m_graphics->DeleteImage(image);
    }
}
std::optional<Fsr31FrameInputs> Fsr31InputCapture::Capture(CommandBuffer& command, TextureCache& cache,
                                                          const ImageInfo& video, const Mailbox* host) {
#if !defined(KYTY_HAS_FSR31)
    (void)command; (void)cache; (void)video; (void)host; return std::nullopt;
#else
    if (m_disabled || (!m_address && !host) || command.IsInvalid()) return std::nullopt;
    auto& gfx = command.GetGraphics();
    Mailbox m {}, check {};
    // Double-read and verify the producer's sequence. Never dereference guest pointers.
    if (host) {
        m = *host;
    } else if (!m_address || !LibKernel::Memory::TryReadBacking(m_address, &m, sizeof(m)) ||
        !LibKernel::Memory::TryReadBacking(m_address, &check, sizeof(check)) ||
        std::memcmp(&m, &check, sizeof(m)) != 0) return std::nullopt;
    if (m.begin <= m_last_sequence ||
        !Valid(m, video, gfx.GetPhysicalDeviceProperties().limits.maxImageDimension2D)) return std::nullopt;
    const auto sequence = m.begin;
    const bool reset = !m_last_sequence || sequence - m_last_sequence != 2 || (m.flags & ResetHistory);
    // The producer must not overwrite this record or its textures before the flip is captured.
    auto& scheduler = command.GetScheduler();
    const auto semaphore = scheduler.GetMasterSemaphore().Handle();
    const auto tick = scheduler.CurrentTick();
    if (m_graphics && (m_graphics != &gfx || m_device != gfx.device || m_semaphore != semaphore || tick <= m_tick)) return std::nullopt;
    if (m_tick) scheduler.Wait(m_tick);
    m_graphics = &gfx; m_device = gfx.device; m_semaphore = semaphore;
    const std::array<const Resource*,6> resources {&m.color,&m.depth,&m.motion,&m.exposure,&m.reactive,&m.composition};
    const auto usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    for (size_t i = 0; i < resources.size(); ++i) {
        if (Absent(*resources[i])) continue;
        if (!Ensure(gfx, m_images[i], NativeFormat(resources[i]->format), i == 3 ? 1 : m.render_width,
                    i == 3 ? 1 : m.render_height, usage)) return std::nullopt;
    }
    if (!Ensure(gfx, m_images[6], vk::Format::eR8G8B8A8Unorm, m.output_width, m.output_height,
                vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc)) return std::nullopt;
    // A partially captured frame may already have GPU work pending: retain its images until retirement.
    command.EndRendering(); m_tick = tick;
    for (size_t i = 0; i < resources.size(); ++i) {
        if (Absent(*resources[i])) continue;
        if (!cache.CopyFsrInput(command, resources[i]->address, resources[i]->bytes, m_images[i])) return std::nullopt;
    }
    PrepareOutput(command.Handle(), m_images[6]);
    Fsr31FrameInputs in {};
    in.color = &m_images[0]; in.depth = &m_images[1]; in.motion = &m_images[2];
    in.exposure = Absent(m.exposure) ? nullptr : &m_images[3];
    in.reactive = Absent(m.reactive) ? nullptr : &m_images[4];
    in.composition = Absent(m.composition) ? nullptr : &m_images[5]; in.output = &m_images[6];
    in.jitter_x = m.jitter_x; in.jitter_y = m.jitter_y;
    in.motion_scale_x = m.motion_scale_x; in.motion_scale_y = m.motion_scale_y;
    in.frame_time_ms = m.frame_time_ms; in.pre_exposure = m.pre_exposure;
    in.camera_near = m.camera_near; in.camera_far = m.camera_far; in.vertical_fov = m.vertical_fov;
    in.meters_per_unit = m.meters_per_unit;
    in.reverse_depth = m.flags & ReverseDepth; in.motion_contains_jitter = m.flags & MotionContainsJitter;
    in.reset_history = reset; in.verified = true;
    m_last_sequence = sequence;
    return in;
#endif
}
} // namespace Libs::Graphics
