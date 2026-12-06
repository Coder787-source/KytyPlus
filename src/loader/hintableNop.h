#pragma once

#include <cstddef>
#include <cstdint>

namespace Loader::X64InstructionEmulator {

// Decode the hint-NOP forms Rosetta may reject, without allocating or decoding
// unrelated instructions. The architectural instruction length limit is 15 bytes.
[[nodiscard]] constexpr std::size_t HintableNopLength(const uint8_t* bytes,
                                                      std::size_t available) noexcept {
	if (bytes == nullptr) {
		return 0;
	}
	const std::size_t limit = available < 15u ? available : 15u;
	std::size_t length = 0;
	while (length < limit) {
		const auto byte = bytes[length];
		if (byte != 0x66u && byte != 0xf2u && byte != 0xf3u &&
		    (byte < 0x40u || byte > 0x4fu)) {
			break;
		}
		++length;
	}
	if (limit - length < 3u || bytes[length] != 0x0fu ||
	    bytes[length + 1] < 0x19u || bytes[length + 1] > 0x1fu) {
		return 0;
	}
	const uint8_t modrm = bytes[length + 2];
	// 0F 1F is NOP /0, not arbitrary reserved /reg encodings.
	if (bytes[length + 1] == 0x1fu && (modrm & 0x38u) != 0u) {
		return 0;
	}
	length += 3u;
	const uint8_t mod = modrm >> 6u;
	const uint8_t rm = modrm & 7u;
	if (mod != 3u) {
		if (rm == 4u) {
			if (length == limit) {
				return 0;
			}
			const uint8_t sib = bytes[length++];
			if (mod == 0u && (sib & 7u) == 5u) {
				length += 4u;
			}
		} else if (mod == 0u && rm == 5u) {
			length += 4u;
		}
		if (mod == 1u) {
			length += 1u;
		} else if (mod == 2u) {
			length += 4u;
		}
	}
	return length <= limit ? length : 0u;
}

} // namespace Loader::X64InstructionEmulator
