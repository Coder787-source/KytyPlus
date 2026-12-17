#ifndef KYTY_GRAPHICS_SHADER_VERTEX_RAW_BOUNDS_H_
#define KYTY_GRAPHICS_SHADER_VERTEX_RAW_BOUNDS_H_

#include <cstdint>
#include <cstdlib>

namespace Libs::Graphics::VertexRawBounds {

// RDNA2 ISA Table 35: unswizzled OOB_SELECT=3 uses a byte extent,
// even with a nonzero index stride. Swizzled mode 3 uses record bounds.
constexpr bool ByteExtent(bool enabled, uint8_t mode, bool swizzled) {
	return enabled && mode == 3 && !swizzled;
}

constexpr bool CanShareBinding(bool existing_byte_extent, bool incoming_byte_extent) {
	// Each byte extent starts at that attribute's own descriptor base.
	return !existing_byte_extent && !incoming_byte_extent;
}

constexpr uint64_t Size(uint32_t stride, uint32_t records, bool byte_extent) {
	return (byte_extent || stride == 0) ? records : static_cast<uint64_t>(stride) * records;
}

inline bool Enabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_VERTEX_RAW_BOUNDS");
		return value != nullptr && value[0] == '1' && value[1] == '\0';
	}();
	return enabled;
}

} // namespace Libs::Graphics::VertexRawBounds

#endif
