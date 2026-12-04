#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// SSE4a bit-field helpers, decoder and Darwin XMM accessor ported from
// KytyPS5/KytyPS5 d3e325159e5ce6cdb580c6f6b360430489fd0cda (GPL-2.0).
// The generic Context adapter permits tests without a native signal frame.
namespace Loader::X64InstructionEmulator::Sse4a {

static uint64_t ExtractBitField(uint64_t value, uint32_t length, uint32_t index) {
	length &= 0x3fu;
	index &= 0x3fu;

	if (length == 0) {
		length = 64;
	}

	if (index >= 64) {
		return 0;
	}

	auto available = 64u - index;
	if (length > available) {
		length = available;
	}

	const uint64_t mask = (length == 64 ? UINT64_MAX : ((uint64_t {1} << length) - 1u));
	return (value >> index) & mask;
}

static uint64_t InsertBitField(uint64_t dst, uint64_t src, uint32_t length, uint32_t index) {
	length &= 0x3fu;
	index &= 0x3fu;

	if (length == 0) {
		length = 64;
	}

	if (index >= 64) {
		return dst;
	}

	auto available = 64u - index;
	if (length > available) {
		length = available;
	}

	const uint64_t mask        = (length == 64 ? UINT64_MAX : ((uint64_t {1} << length) - 1u));
	const uint64_t shifted     = (index == 0 ? mask : (mask << index));
	const uint64_t src_shifted = (src & mask) << index;

	return (dst & ~shifted) | src_shifted;
}

template <class Context>
bool Emulate(Context& context) noexcept {
	const auto*   rip    = reinterpret_cast<const uint8_t*>(context.Rip());
	const uint8_t prefix = rip[0];
	if (prefix != 0x66 && prefix != 0xf2) {
		return false;
	}

	size_t  offset = 1;
	uint8_t rex    = 0;
	if ((rip[offset] & 0xf0u) == 0x40u) {
		rex = rip[offset++];
	}
	if (rip[offset] != 0x0f) {
		return false;
	}
	const bool register_form = rip[offset + 1] == 0x79;
	if (rip[offset + 1] != 0x78 && !register_form) {
		return false;
	}

	const uint8_t modrm = rip[offset + 2];
	if ((modrm & 0xc0u) != 0xc0u) {
		return false;
	}

	const uint8_t reg = ((modrm >> 3u) & 0x07u) | ((rex & 0x04u) << 1u);
	const uint8_t rm  = (modrm & 0x07u) | ((rex & 0x01u) << 3u);

	// Immediate EXTRQ encodes its destination in r/m; the two-register form uses reg.
	uint8_t dest_index = reg;
	if (prefix == 0x66 && !register_form) {
		dest_index = rm;
	}
	auto* dest_xmm = context.Xmm(dest_index);
	auto* src_xmm  = context.Xmm(rm);
	if (dest_xmm == nullptr || src_xmm == nullptr) {
		return false;
	}
	uint64_t dest[2] {};
	uint64_t source[2] {};
	std::memcpy(dest, dest_xmm, sizeof(dest));
	std::memcpy(source, src_xmm, sizeof(source));
	uint8_t length             = 0;
	uint8_t index              = 0;
	size_t  instruction_length = offset + 3;
	if (register_form) {
		// EXTRQ controls occupy the low quadword; INSERTQ uses the upper quadword.
		const uint64_t controls = source[prefix == 0x66 ? 0 : 1];
		length                  = static_cast<uint8_t>(controls);
		index                   = static_cast<uint8_t>(controls >> 8u);
	} else {
		length = rip[offset + 3];
		index  = rip[offset + 4];
		instruction_length += 2;
	}
	if (prefix == 0x66) {
		dest[0] = ExtractBitField(dest[0], length, index);
		dest[1] = 0;
	} else {
		dest[0] = InsertBitField(dest[0], source[0], length, index);
	}
	std::memcpy(dest_xmm, dest, sizeof(dest));
	if constexpr (requires { context.LogFirstTrap(prefix); }) {
		context.LogFirstTrap(prefix);
	}
	context.Advance(instruction_length);
	return true;
}

} // namespace Loader::X64InstructionEmulator::Sse4a

#if defined(__APPLE__) && defined(__x86_64__)
#include <atomic>
#include <sys/ucontext.h>
#include <unistd.h>

namespace Loader::X64InstructionEmulator::Sse4a {

struct DarwinContext {
	ucontext_t* native;

	[[nodiscard]] uint64_t Rip() const {
		return static_cast<uint64_t>(native->uc_mcontext->__ss.__rip);
	}
	void Advance(size_t length) {
		native->uc_mcontext->__ss.__rip += static_cast<uint64_t>(length);
	}
	// Darwin names the XMM file __fpu_xmm0..__fpu_xmm15 instead of exposing an array.
	[[nodiscard]] void* Xmm(uint8_t index) const {
		auto* fs = &native->uc_mcontext->__fs;
		switch (index) {
			case 0: return &fs->__fpu_xmm0;
			case 1: return &fs->__fpu_xmm1;
			case 2: return &fs->__fpu_xmm2;
			case 3: return &fs->__fpu_xmm3;
			case 4: return &fs->__fpu_xmm4;
			case 5: return &fs->__fpu_xmm5;
			case 6: return &fs->__fpu_xmm6;
			case 7: return &fs->__fpu_xmm7;
			case 8: return &fs->__fpu_xmm8;
			case 9: return &fs->__fpu_xmm9;
			case 10: return &fs->__fpu_xmm10;
			case 11: return &fs->__fpu_xmm11;
			case 12: return &fs->__fpu_xmm12;
			case 13: return &fs->__fpu_xmm13;
			case 14: return &fs->__fpu_xmm14;
			case 15: return &fs->__fpu_xmm15;
			default: return nullptr;
		}
	}

	// Retain upstream's first-trap diagnostic, without allocating or locking
	// inside the SIGILL handler.
	void LogFirstTrap(uint8_t prefix) const noexcept {
		static std::atomic_flag logged[2] {};
		const unsigned slot = prefix == 0x66 ? 0 : 1;
		if (logged[slot].test_and_set(std::memory_order_relaxed)) return;
		// INSERTQ needs two extra characters; build the message from fixed pieces.
		const char* name = slot == 0 ? "extrq" : "insertq";
		constexpr char lead[] = "AMD CPU compatibility: trapping ";
		constexpr char middle[] = " (first at 0x";
		char line[96];
		size_t n = 0;
		for (size_t i = 0; i < sizeof(lead) - 1; ++i) line[n++] = lead[i];
		for (size_t i = 0; name[i] != '\0'; ++i) line[n++] = name[i];
		for (size_t i = 0; i < sizeof(middle) - 1; ++i) line[n++] = middle[i];
		const auto rip = Rip();
		constexpr char hex[] = "0123456789abcdef";
		for (int shift = 60; shift >= 0; shift -= 4) line[n++] = hex[(rip >> shift) & 15];
		line[n++] = ')';
		line[n++] = '\n';
		(void)::write(STDERR_FILENO, line, n);
	}
};

inline bool EmulateDarwin(void* native) noexcept {
	auto* uc = static_cast<ucontext_t*>(native);
	if (!uc || !uc->uc_mcontext) return false;
	DarwinContext context{uc};
	return Emulate(context);
}

} // namespace Loader::X64InstructionEmulator::Sse4a
#endif
