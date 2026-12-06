#include "loader/stackAvxStore.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <xbyak/xbyak_util.h>

namespace {
using namespace Xbyak::util;
void Check(bool value, const char* message) {
    if (!value) {
        std::fprintf(stderr, "Stack AVX regression: %s\n", message);
        std::abort();
    }
}
struct Result {
    uint64_t written[4];
    uint64_t source[4];
    uint64_t scratch;
    uint64_t flags_before;
    uint64_t flags_after;
    uint64_t stack_before;
    uint64_t stack_after;
};
void Run(unsigned reg, int32_t displacement) {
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
    code.lea(rsp, ptr[rsp - 512]);
    // Preserve Windows' nonvolatile XMM state for high-register test cases.
    code.movdqu(ptr[rsp + 448], xmm);
    code.vmovdqu(ymm, ptr[input]);
    code.mov(r11, UINT64_C(0xfedcba9876543210));
    code.mov(qword[output + offsetof(Result, stack_before)], rsp);
    code.stc();
    code.pushfq();
    code.pop(rax);
    code.mov(qword[output + offsetof(Result, flags_before)], rax);
    Loader::StackAvxStore::Emit(code, reg, displacement);
    code.pushfq();
    code.pop(rax);
    code.mov(qword[output + offsetof(Result, flags_after)], rax);
    code.mov(qword[output + offsetof(Result, scratch)], r11);
    code.mov(qword[output + offsetof(Result, stack_after)], rsp);
    code.vmovdqu(ptr[output + offsetof(Result, source)], ymm);
    for (int i = 0; i < 4; ++i) {
        code.mov(rax, qword[rsp + displacement + i * 8]);
        code.mov(qword[output + offsetof(Result, written) + i * 8], rax);
    }
    code.vzeroupper();
    code.movdqu(xmm, ptr[rsp + 448]);
    code.lea(rsp, ptr[rsp + 512]);
    code.ret();
    code.ready();
#ifdef XBYAK_NO_EXCEPTION
    Check(Xbyak::GetError() == 0, "machine-code generation");
#endif
    const uint64_t source[4] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL,
                                0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
    Result result{};
    code.getCode<void (*)(const uint64_t*, Result*)>()(source, &result);
    Check(std::memcmp(result.written, source, sizeof(source)) == 0, "all 32 bytes stored in order");
    Check(std::memcmp(result.source, source, sizeof(source)) == 0, "source YMM unchanged");
    Check(result.scratch == UINT64_C(0xfedcba9876543210), "R11 unchanged");
    Check(result.flags_before == result.flags_after, "RFLAGS unchanged");
    Check(result.stack_before == result.stack_after, "RSP unchanged");
}
} // namespace

int main() {
    Check(Loader::StackAvxStore::SupportedDisplacement(0x90), "reported displacement");
    Check(Loader::StackAvxStore::SupportedDisplacement(-8), "accept signed direct displacement");
    Check(!Loader::StackAvxStore::SupportedStackDisplacement(-8), "reject negative stack-spill displacement");
    Check(!Loader::StackAvxStore::SupportedDisplacement(INT32_MAX), "reject overflowing displacement");
    const Xbyak::util::Cpu cpu;
    Check(cpu.has(Xbyak::util::Cpu::tAVX), "AVX required");
    for (unsigned reg: {0u, 5u, 15u}) {
        for (int32_t disp: {0, 1, 0x90}) Run(reg, disp);
    }
    std::puts("Stack AVX scalar-store regression passed (9 cases)");
}
