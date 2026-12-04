#pragma once

#include <cstdint>
#include <limits>
#include <xbyak/xbyak.h>

namespace Loader::StackAvxStore {

// Only positive RSP-relative stores are lowered. The scratch spill remains
// below the original guest red zone and cannot alias the destination.
inline constexpr int64_t SpillSize = 128 + sizeof(uint64_t);

[[nodiscard]] constexpr bool SupportedDisplacement(int64_t displacement) noexcept {
    return displacement >= 0 &&
           displacement <= (std::numeric_limits<int32_t>::max)() - SpillSize - 24;
}

// VMOVUPS m256, ymm: four ordinary scalar GPR stores. Restore the source
// YMM before each potentially faulting destination access. No flags change.
// The existing recoverable page-fault handler can resume at each scalar MOV.
inline void Emit(Xbyak::CodeGenerator& code, unsigned source, int32_t displacement) {
    using namespace Xbyak::util;
    const Xbyak::Xmm xmm(source);
    const Xbyak::Ymm ymm(source);
    const auto offset = static_cast<int32_t>(displacement + SpillSize);
    code.lea(rsp, ptr[rsp - SpillSize]);
    code.mov(qword[rsp], r11);

    code.vmovq(r11, xmm);
    code.mov(qword[rsp + offset], r11);
    code.vpextrq(r11, xmm, 1);
    code.mov(qword[rsp + offset + 8], r11);

    // 0x01 exchanges the two 128-bit lanes without changing their contents.
    // Swap back before each store so the original YMM remains visible at a fault.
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

} // namespace Loader::StackAvxStore
