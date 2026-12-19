#pragma once

#include <cstddef>
#include <cstdint>

namespace Libs::Graphics::BindlessLateViewRetry {

// Existing record retry cadence: after 4, 8, 16, 32 and 64 frames.
inline constexpr uint32_t Attempts = 5;
inline constexpr uint32_t MaxDirectAttemptsPerFrame = 32;
inline constexpr std::size_t MaxQueueForDirectRetry = 256;

[[nodiscard]] constexpr bool CanQueue(bool direct, uint32_t attempt, std::size_t queued) {
	return attempt < Attempts && (!direct || queued < MaxQueueForDirectRetry);
}

[[nodiscard]] constexpr uint64_t DelayFrames(uint32_t attempt) {
	return attempt < Attempts ? (4ull << attempt) : 0;
}

[[nodiscard]] constexpr bool AlreadyResolved(bool descriptor_unchanged, bool settled,
                                             bool direct_retry, bool has_slot) {
	// A placeholder is deliberately marked settled to suppress per-draw feedback. A direct
	// heap retry can still resolve it when residency changes without changing the T# words.
	return descriptor_unchanged && settled && (!direct_retry || has_slot);
}

} // namespace Libs::Graphics::BindlessLateViewRetry