#include "loader/stackAvxStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <xbyak/xbyak_util.h>

namespace {
using namespace Xbyak::util;

void Check(bool value, const char *message) {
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

bool IsCalleeSaved(unsigned reg) {
#if defined(_WIN32)
  return reg == 3 || reg == 5 || reg == 6 || reg == 7 || reg >= 12;
#else
  return reg == 3 || reg == 5 || reg >= 12;
#endif
}

void RunBase(unsigned reg, int32_t displacement) {
  Xbyak::CodeGenerator code(4096);
  const Xbyak::Reg64 base(reg);
#if defined(_WIN32)
  const Xbyak::Reg64 input = rcx;
  const Xbyak::Reg64 output = rdx;
#else
  const Xbyak::Reg64 input = rdi;
  const Xbyak::Reg64 output = rsi;
#endif
  const Xbyak::Ymm ymm(0);
  if (IsCalleeSaved(reg)) {
    code.push(base);
  }
  code.vmovdqu(ymm, ptr[input]);
  if (base.getIdx() != output.getIdx()) {
    code.mov(base, output);
  }
  code.stc();
  code.pushfq();
  code.pop(qword[base + displacement + offsetof(Result, flags_before)]);
  code.push(rsp);
  code.pop(qword[base + displacement + offsetof(Result, stack_before)]);
  if (reg != 11) {
    code.mov(r11, UINT64_C(0xfedcba9876543210));
  }
  Loader::StackAvxStore::Emit(code, 0, base, displacement);
  code.pushfq();
  code.pop(qword[base + displacement + offsetof(Result, flags_after)]);
  code.push(rsp);
  code.pop(qword[base + displacement + offsetof(Result, stack_after)]);
  code.vmovdqu(ptr[base + displacement + offsetof(Result, source)], ymm);
  if (reg != 11) {
    code.mov(qword[base + displacement + offsetof(Result, scratch)], r11);
  }
  code.vzeroupper();
  if (IsCalleeSaved(reg)) {
    code.pop(base);
  }
  code.ret();
  code.ready();

  const uint64_t source[4] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL,
                              0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  Result result{};
  const auto base_address =
      reinterpret_cast<uintptr_t>(&result) -
      static_cast<uintptr_t>(static_cast<int64_t>(displacement));
  code.getCode<void (*)(const uint64_t *, void *)>()(
      source, reinterpret_cast<void *>(base_address));

  Check(std::memcmp(result.written, source, sizeof(source)) == 0,
        "all 32 bytes stored through GPR base");
  Check(std::memcmp(result.source, source, sizeof(source)) == 0,
        "source YMM unchanged");
  Check(result.flags_before == result.flags_after, "RFLAGS unchanged");
  Check(result.stack_before == result.stack_after, "RSP unchanged");
  if (reg != 11) {
    Check(result.scratch == UINT64_C(0xfedcba9876543210), "R11 unchanged");
  }
}

#if !defined(__APPLE__)
void RunLegacyRsp() {
  Xbyak::CodeGenerator code(4096);
#if defined(_WIN32)
  const auto input = rcx;
  const auto output = rdx;
#else
  const auto input = rdi;
  const auto output = rsi;
#endif
  const Xbyak::Ymm ymm(0);
  code.lea(rsp, ptr[rsp - 512]);
  code.vmovdqu(ymm, ptr[input]);
  code.mov(r11, UINT64_C(0xfedcba9876543210));
  code.stc();
  code.pushfq();
  code.pop(qword[output + offsetof(Result, flags_before)]);
  code.push(rsp);
  code.pop(qword[output + offsetof(Result, stack_before)]);
  Loader::StackAvxStore::Emit(code, 0, 0x90);
  code.pushfq();
  code.pop(qword[output + offsetof(Result, flags_after)]);
  code.push(rsp);
  code.pop(qword[output + offsetof(Result, stack_after)]);
  code.mov(qword[output + offsetof(Result, scratch)], r11);
  code.vmovdqu(ptr[output + offsetof(Result, source)], ymm);
  for (int i = 0; i < 4; ++i) {
    code.mov(rax, qword[rsp + 0x90 + i * 8]);
    code.mov(qword[output + offsetof(Result, written) + i * 8], rax);
  }
  code.vzeroupper();
  code.lea(rsp, ptr[rsp + 512]);
  code.ret();
  code.ready();

  const uint64_t source[4] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL,
                              0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  Result result{};
  code.getCode<void (*)(const uint64_t *, Result *)>()(source, &result);
  Check(std::memcmp(result.written, source, sizeof(source)) == 0,
        "legacy RSP lowering stores all 32 bytes");
  Check(std::memcmp(result.source, source, sizeof(source)) == 0,
        "legacy RSP lowering preserves source YMM");
  Check(result.scratch == UINT64_C(0xfedcba9876543210),
        "legacy RSP lowering preserves R11");
  Check(result.flags_before == result.flags_after,
        "legacy RSP lowering preserves RFLAGS");
  Check(result.stack_before == result.stack_after,
        "legacy RSP lowering preserves RSP");
}
#endif
void RunRsp() {
  Xbyak::CodeGenerator code(4096);
#if defined(_WIN32)
  const auto input = rcx;
  const auto output = rdx;
#else
  const auto input = rdi;
  const auto output = rsi;
#endif
  const Xbyak::Ymm ymm(0);
  code.lea(rsp, ptr[rsp - 512]);
  code.mov(r10, output);
  code.vmovdqu(ymm, ptr[input]);
  code.mov(r11, UINT64_C(0xfedcba9876543210));
  code.stc();
  code.pushfq();
  code.pop(qword[r10 + offsetof(Result, flags_before)]);
  code.push(rsp);
  code.pop(qword[r10 + offsetof(Result, stack_before)]);
  Loader::StackAvxStore::Emit(code, 0, rsp, 128);
  code.pushfq();
  code.pop(qword[r10 + offsetof(Result, flags_after)]);
  code.push(rsp);
  code.pop(qword[r10 + offsetof(Result, stack_after)]);
  code.vmovdqu(ptr[r10 + offsetof(Result, source)], ymm);
  code.mov(qword[r10 + offsetof(Result, scratch)], r11);
  for (int i = 0; i < 4; ++i) {
    code.mov(rax, qword[rsp + 128 + i * 8]);
    code.mov(qword[r10 + offsetof(Result, written) + i * 8], rax);
  }
  code.vzeroupper();
  code.lea(rsp, ptr[rsp + 512]);
  code.ret();
  code.ready();

  const uint64_t source[4] = {0x0123456789abcdefULL, 0xfedcba9876543210ULL,
                              0x1122334455667788ULL, 0x99aabbccddeeff00ULL};
  Result result{};
  code.getCode<void (*)(const uint64_t *, Result *)>()(source, &result);
  Check(std::memcmp(result.written, source, sizeof(source)) == 0,
        "all 32 bytes stored through RSP base");
  Check(std::memcmp(result.source, source, sizeof(source)) == 0,
        "RSP-base source YMM unchanged");
  Check(result.scratch == UINT64_C(0xfedcba9876543210),
        "RSP-base R11 unchanged");
  Check(result.flags_before == result.flags_after, "RSP-base RFLAGS unchanged");
  Check(result.stack_before == result.stack_after, "RSP unchanged");
}
} // namespace

int main() {
  Check(Loader::StackAvxStore::SupportedDisplacement(INT32_MIN),
        "accept minimum signed displacement");
  Check(Loader::StackAvxStore::SupportedDisplacement(-8),
        "accept negative displacement");
  Check(Loader::StackAvxStore::SupportedDisplacement(0x90),
        "accept reported displacement");
  Check(Loader::StackAvxStore::SupportedDisplacement(INT32_MAX - 24),
        "accept maximum non-overflowing displacement");
  Check(!Loader::StackAvxStore::SupportedDisplacement(INT32_MAX - 23),
        "reject positive displacement overflow");
  Check(Loader::StackAvxStore::SupportedStackDisplacement(0x90),
        "accept legacy RSP displacement");
  Check(!Loader::StackAvxStore::SupportedStackDisplacement(-8),
        "reject negative legacy RSP displacement");
  Check(!Loader::StackAvxStore::SupportedStackDisplacement(INT32_MAX),
        "reject overflowing legacy RSP displacement");

#if !defined(__APPLE__)
  const Xbyak::util::Cpu cpu;
  Check(cpu.has(Xbyak::util::Cpu::tAVX), "AVX required outside Rosetta");
#endif
  const std::array<unsigned, 15> bases = {0u, 1u,  2u,  3u,  5u,  6u,  7u, 8u,
                                          9u, 10u, 11u, 12u, 13u, 14u, 15u};
  size_t cases = 0;
  for (const unsigned base : bases) {
    for (const int32_t displacement : {0, 1, -8, 0x90}) {
      RunBase(base, displacement);
      ++cases;
    }
  }
  RunRsp();
  ++cases;
#if !defined(__APPLE__)
  RunLegacyRsp();
  ++cases;
#endif
  std::printf("Stack AVX scalar-store regression passed (%zu cases)\n", cases);
  return 0;
}