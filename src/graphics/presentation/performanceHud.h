#pragma once

#include <atomic>
#include <cstdint>

namespace Libs::Graphics {

// Lock-free counters shared by the renderer, presenter and optional HUD.
// Guest flips are counted separately from repeated host presentations.
inline std::atomic_bool g_performance_hud {false};
inline std::atomic<uint64_t> g_guest_flip_count {0};
inline std::atomic<uint64_t> g_guest_flip_extent {0};
inline std::atomic<uint64_t> g_shader_permutations {0};
inline std::atomic_bool g_present_nearest {false};
inline std::atomic_bool g_present_spatial {false};
inline std::atomic_bool g_present_temporal {false};
inline std::atomic<uint64_t> g_present_upscale_extent {0};

inline void RecordGuestFlip(uint32_t width, uint32_t height) noexcept {
    g_guest_flip_extent.store((static_cast<uint64_t>(width) << 32) | height,
                              std::memory_order_relaxed);
    g_guest_flip_count.fetch_add(1, std::memory_order_relaxed);
}

} // namespace Libs::Graphics
