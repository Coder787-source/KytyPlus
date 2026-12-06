#include "loader/stackAvxStore.h"
#include "loader/hintableNop.h"
#include "graphics/presentation/window/presentProbeContent.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <xbyak/xbyak_util.h>

namespace {
using namespace Xbyak::util;
using Loader::X64InstructionEmulator::HintableNopLength;

void Check(bool condition, const char* text) {
    if (!condition) {
        std::fprintf(stderr, "ASTRO BOT regression: %s\n", text);
        std::abort();
    }
}

template <std::size_t N>
void CheckNop(const std::array<uint8_t, N>& bytes, std::size_t expected) {
    Check(HintableNopLength(bytes.data(), bytes.size()) == expected, "hint-NOP length");
    if (expected != 0) {
        for (std::size_t size = 0; size < expected; ++size) {
            Check(HintableNopLength(bytes.data(), size) == 0, "truncated hint-NOP");
        }
    }
}

struct StoreResult {
    uint64_t guard_before;
    uint64_t written[4];
    uint64_t guard_after;
    uint64_t source[4];
    uint64_t flags_before;
    uint64_t flags_after;
    uint64_t base_after;
    uint64_t index_after;
};

void CheckStore(unsigned reg, int32_t displacement, unsigned scale, bool high_index) {
    Xbyak::CodeGenerator code(4096);
    const Xbyak::Ymm ymm(reg);
    const Xbyak::Xmm xmm(reg);
#if defined(_WIN32)
    const auto input = rcx;
    const auto output = rdx;
#else
    const auto input = rdi;
    const auto output = rsi;
#endif
    const Xbyak::Reg64 index = high_index ? r12 : r11;
    constexpr int index_value = 7;
    const auto base_offset = static_cast<int32_t>(offsetof(StoreResult, written)) -
                             displacement - (scale ? index_value * static_cast<int>(scale) : 0);
    code.push(r12);
    code.lea(rsp, ptr[rsp - 64]);
    code.movdqu(ptr[rsp], xmm);
    code.vmovdqu(ymm, ptr[input]);
    code.lea(r10, ptr[output + base_offset]);
    code.mov(index, index_value);
    code.stc();
    code.pushfq();
    code.pop(rax);
    code.mov(qword[output + offsetof(StoreResult, flags_before)], rax);
    if (scale) {
        Loader::StackAvxStore::Emit(code, reg, r10, index, scale, displacement);
    } else {
        Loader::StackAvxStore::Emit(code, reg, r10, displacement);
    }
    code.pushfq();
    code.pop(rax);
    code.mov(qword[output + offsetof(StoreResult, flags_after)], rax);
    code.mov(qword[output + offsetof(StoreResult, base_after)], r10);
    code.mov(qword[output + offsetof(StoreResult, index_after)], index);
    code.vmovdqu(ptr[output + offsetof(StoreResult, source)], ymm);
    code.vzeroupper();
    code.movdqu(xmm, ptr[rsp]);
    code.lea(rsp, ptr[rsp + 64]);
    code.pop(r12);
    code.ret();
    code.ready();
#ifdef XBYAK_NO_EXCEPTION
    Check(Xbyak::GetError() == 0, "Xbyak emission");
#endif
    const uint64_t input_data[4] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL,
                                   0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
    StoreResult result {};
    result.guard_before = 0x1234;
    result.guard_after = 0x5678;
    code.getCode<void (*)(const uint64_t*, StoreResult*)>()(input_data, &result);
    Check(std::memcmp(result.written, input_data, sizeof(input_data)) == 0, "32-byte indexed store");
    Check(std::memcmp(result.source, input_data, sizeof(input_data)) == 0, "YMM preserved");
    Check(result.guard_before == 0x1234 && result.guard_after == 0x5678, "adjacent memory");
    Check(result.flags_before == result.flags_after, "flags preserved");
    Check(result.base_after == reinterpret_cast<uintptr_t>(&result) + base_offset, "base preserved");
    Check(result.index_after == index_value, "index preserved");
}
} // namespace

int main() {
    CheckNop(std::array<uint8_t, 5>{0x66, 0x0f, 0x19, 0x04, 0x00}, 5);
    CheckNop(std::array<uint8_t, 8>{0xf2, 0x66, 0x48, 0x0f, 0x1f, 0x44, 0x24, 0x08}, 8);
    CheckNop(std::array<uint8_t, 9>{0xf3, 0x0f, 0x1f, 0x84, 0x25, 0x11, 0x22, 0x33, 0x44}, 9);
    CheckNop(std::array<uint8_t, 7>{0x0f, 0x1f, 0x05, 0x11, 0x22, 0x33, 0x44}, 7);
    CheckNop(std::array<uint8_t, 3>{0x0f, 0x1f, 0xc0}, 3);
    CheckNop(std::array<uint8_t, 3>{0x0f, 0x1f, 0xc8}, 0);
    CheckNop(std::array<uint8_t, 3>{0x66, 0x0f, 0x0b}, 0);
    CheckNop(std::array<uint8_t, 4>{0xf0, 0x0f, 0x1f, 0x00}, 0);
    std::array<uint8_t, 16> too_long {};
    too_long.fill(0x66);
    too_long[13] = 0x0f; too_long[14] = 0x1f; too_long[15] = 0x00;
    CheckNop(too_long, 0);
    Check(HintableNopLength(nullptr, 15) == 0, "null instruction pointer");

    using Loader::StackAvxStore::SupportedIndexScale;
    Check(!SupportedIndexScale(4, 2) && !SupportedIndexScale(16, 1) &&
          !SupportedIndexScale(1, 3) && SupportedIndexScale(12, 8), "SIB validation");
    const Xbyak::util::Cpu cpu;
    Check(cpu.has(Xbyak::util::Cpu::tAVX), "AVX host");
    for (unsigned reg : {0u, 5u, 15u}) {
        for (int32_t displacement : {-32, -1, 0, 1, 32, 144}) {
            for (unsigned scale : {0u, 1u, 2u, 4u, 8u}) {
                CheckStore(reg, displacement, scale, false);
                CheckStore(reg, displacement, scale, true);
            }
        }
    }

    using Libs::Graphics::ProbeFrameContent;
    const std::array<uint8_t, 12> flat {1,2,3,4,1,2,3,4,1,2,3,4};
    auto content = ProbeFrameContent(flat.data(), flat.size(), 4);
    Check(content.lit_bytes == 12 && content.pixels == 3 && content.varying_pixels == 0,
          "nonzero clear color is uniform");
    auto varied = flat;
    varied[4] = 5;
    content = ProbeFrameContent(varied.data(), varied.size(), 4);
    Check(content.lit_bytes == 12 && content.pixels == 3 && content.varying_pixels == 1,
          "one differing pixel");
    Check(ProbeFrameContent(flat.data(), flat.size(), 0).pixels == 0, "invalid element size");
    std::puts("ASTRO BOT compatibility: 180 indexed/base AVX cases, hint-NOP and frame probe tests passed");
}
