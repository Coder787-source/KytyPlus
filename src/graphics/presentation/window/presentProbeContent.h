#pragma once

#include <cstdint>
#include <cstring>

namespace Libs::Graphics {

struct PresentProbeContent {
	uint64_t lit_bytes = 0;
	uint64_t hash = 14695981039346656037ull;
	uint64_t varying_pixels = 0;
	uint64_t pixels = 0;
};

[[nodiscard]] inline PresentProbeContent ProbeFrameContent(const uint8_t* bytes, uint64_t size,
                                                           uint32_t pixel_size) noexcept {
	PresentProbeContent result {};
	if (bytes == nullptr || pixel_size == 0u || size < pixel_size) {
		return result;
	}
	for (uint64_t i = 0; i < size; ++i) {
		result.lit_bytes += bytes[i] != 0;
	}
	// Retain the historical word hash for comparison with old tester logs.
	for (uint64_t i = 0; i + 4 <= size; i += 4) {
		uint32_t word = 0;
		std::memcpy(&word, bytes + i, sizeof(word));
		result.hash = (result.hash ^ word) * 1099511628211ull;
	}
	result.pixels = size / pixel_size;
	for (uint64_t i = 1; i < result.pixels; ++i) {
		result.varying_pixels += std::memcmp(bytes, bytes + i * pixel_size, pixel_size) != 0;
	}
	return result;
}

} // namespace Libs::Graphics
