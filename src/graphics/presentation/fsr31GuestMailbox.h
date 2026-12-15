#pragma once
#include <cstdint>
#include <atomic>
#include <type_traits>

// Host/guest ABI v1. For a cooperating game renderer or a title-specific hook.
// Never use fabricated values: publish the actual pre-UI render targets and camera constants.
namespace KytyFsr31Guest {
inline constexpr uint32_t Magic = 0x31335346; // FS31, little-endian
inline constexpr uint32_t Version = 1;
enum class Format : uint32_t { None, Rgba8, R32Float, D32Float, Rg16Float, Rg32Float,
                              Rg16Exposure, R8Mask, Rgba16Float, Rg32Exposure };
struct Resource {
    uint64_t address = 0;
    uint64_t bytes = 0; // exact guest image allocation span, including tiling/padding
    Format format = Format::None;
    uint32_t reserved = 0;
};
enum Flags : uint32_t { ReverseDepth = 1, MotionContainsJitter = 2, ResetHistory = 4 };
struct alignas(8) Mailbox {
    uint64_t begin = 0; // even, nonzero frame serial once committed
    uint32_t magic = Magic;
    uint32_t version = Version;
    uint64_t video_out_address = 0;
    uint32_t render_width = 0, render_height = 0;
    uint32_t output_width = 0, output_height = 0;
    uint32_t flags = 0, reserved = 0;
    Resource color, depth, motion, exposure, reactive, composition;
    float jitter_x = 0, jitter_y = 0;
    float motion_scale_x = 0, motion_scale_y = 0;
    float frame_time_ms = 0, pre_exposure = 0;
    float camera_near = 0, camera_far = 0;
    float vertical_fov = 0, meters_per_unit = 0;
    uint64_t end = 0;
};
static_assert(std::is_trivially_copyable_v<Mailbox> && sizeof(Mailbox) == 240);
// Call on the game CPU after the matching scene commands have been recorded,
// before submitting the corresponding flip. Do not overwrite this mailbox until
// the emulator has consumed the flip. serial must be increasing and nonzero.
inline void Publish(Mailbox& target, Mailbox source, uint64_t serial) {
    if (!serial || serial > UINT64_MAX / 2) return;
    const uint64_t seq = serial * 2;
    std::atomic_ref<uint64_t> first(target.begin), last(target.end);
    first.store(seq | 1, std::memory_order_seq_cst);
    // The payload must not include the sequence words; publish them separately.
    target.magic = Magic; target.version = Version;
    target.video_out_address = source.video_out_address;
    target.render_width = source.render_width; target.render_height = source.render_height;
    target.output_width = source.output_width; target.output_height = source.output_height;
    target.flags = source.flags; target.reserved = 0;
    target.color = source.color; target.depth = source.depth; target.motion = source.motion;
    target.exposure = source.exposure; target.reactive = source.reactive; target.composition = source.composition;
    target.jitter_x = source.jitter_x; target.jitter_y = source.jitter_y;
    target.motion_scale_x = source.motion_scale_x; target.motion_scale_y = source.motion_scale_y;
    target.frame_time_ms = source.frame_time_ms; target.pre_exposure = source.pre_exposure;
    target.camera_near = source.camera_near; target.camera_far = source.camera_far;
    target.vertical_fov = source.vertical_fov; target.meters_per_unit = source.meters_per_unit;
    last.store(seq, std::memory_order_release);
    first.store(seq, std::memory_order_release);
}
} // namespace KytyFsr31Guest
