#pragma once

#include <cstdint>
#include <limits>
#include <xbyak/xbyak.h>

namespace Loader::StackAvxStore {

inline constexpr int64_t SpillSize = 128 + sizeof(uint64_t);

[[nodiscard]] constexpr bool SupportedStackDisplacement(int64_t displacement) noexcept {
	return displacement >= 0 &&
	       displacement <= (std::numeric_limits<int32_t>::max)() - SpillSize - 24;
}

[[nodiscard]] constexpr bool SupportedDisplacement(int64_t displacement) noexcept {
	return displacement >= (std::numeric_limits<int32_t>::min)() &&
	       displacement <= (std::numeric_limits<int32_t>::max)() - 24;
}

// Keep the existing RSP-relative lowering on Windows and Linux. Its temporary
// spill is below the guest red zone and is restored before returning.
inline void Emit(Xbyak::CodeGenerator& code, unsigned source, int32_t displacement) {
	using namespace Xbyak::util;
	const Xbyak::Xmm xmm(source);
	const Xbyak::Ymm ymm(source);
	const auto       offset = static_cast<int32_t>(displacement + SpillSize);
	code.lea(rsp, ptr[rsp - SpillSize]);
	code.mov(qword[rsp], r11);

	code.vmovq(r11, xmm);
	code.mov(qword[rsp + offset], r11);
	code.vpextrq(r11, xmm, 1);
	code.mov(qword[rsp + offset + 8], r11);

	// Swap the YMM lanes only while extracting the upper 128-bit lane.
	// Restore the original YMM before each potentially faulting memory store.
	code.vperm2f128(ymm, ymm, ymm, 0x01);
	code.vmovq(r11, xmm);
	code.vperm2f128(ymm, ymm, ymm, 0x01);
	code.mov(qword[rsp + offset + 16], r11);

	code.vperm2f128(ymm, ymm, ymm, 0x01);
	code.vpextrq(r11, xmm, 1);
	code.vperm2f128(ymm, ymm, ymm, 0x01);
	code.mov(qword[rsp + offset + 24], r11);

	code.mov(r11, qword[rsp]);
	code.lea(rsp, ptr[rsp + SpillSize]);
}

[[nodiscard]] constexpr bool SupportedIndexScale(int index, unsigned scale) noexcept {
	return index == -1 ? scale == 0u :
	       index >= 0 && index < 16 && index != 4 &&
	       (scale == 1u || scale == 2u || scale == 4u || scale == 8u);
}

// Rosetta 2 can synchronously fault while translating 256-bit memory stores.
// Preserve the original base/index registers and avoid touching the guest stack.
inline void Emit(Xbyak::CodeGenerator& code, unsigned source, const Xbyak::RegExp& address,
                 int32_t displacement) {
	using namespace Xbyak::util;
	const Xbyak::Xmm xmm(source);
	const Xbyak::Ymm ymm(source);
	code.vmovq(qword[address + displacement], xmm);
	code.vpextrq(qword[address + displacement + 8], xmm, 1);
	code.vperm2f128(ymm, ymm, ymm, 0x01);
	code.vmovq(qword[address + displacement + 16], xmm);
	code.vpextrq(qword[address + displacement + 24], xmm, 1);
	code.vperm2f128(ymm, ymm, ymm, 0x01);
}

inline void Emit(Xbyak::CodeGenerator& code, unsigned source, const Xbyak::Reg64& base,
                 int32_t displacement) {
	Emit(code, source, Xbyak::RegExp(base), displacement);
}

inline void Emit(Xbyak::CodeGenerator& code, unsigned source, const Xbyak::Reg64& base,
                 const Xbyak::Reg64& index, unsigned scale, int32_t displacement) {
	Emit(code, source, Xbyak::RegExp(base) + index * scale, displacement);
}

} // namespace Loader::StackAvxStore
