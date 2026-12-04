#include "loader/sse4aEmulation.h"
#include <array>
#include <cassert>
#include <cstdio>

using Loader::X64InstructionEmulator::Sse4a::Emulate;
struct Context {
    const uint8_t* ip = nullptr;
    std::array<std::array<uint64_t, 2>, 16> xmm{};
    uint64_t Rip() const { return reinterpret_cast<uint64_t>(ip); }
    void Advance(size_t n) { ip += n; }
    void* Xmm(unsigned n) { return n < xmm.size() ? xmm[n].data() : nullptr; }
};


#if defined(__APPLE__) && defined(__x86_64__)
#include <csignal>
#include <unistd.h>

static volatile std::sig_atomic_t trap_count = 0;
static void HandleIllegal(int, siginfo_t*, void* native) {
    if (!Loader::X64InstructionEmulator::Sse4a::EmulateDarwin(native)) _exit(1);
    trap_count = trap_count + 1;
}

// Exercise actual Darwin SIGILL delivery and restoration, using the exact
// instruction reported in #27, not only a synthetic XMM register file.
static void TestDarwinSignal() {
    struct sigaction action{}, old{};
    action.sa_sigaction = HandleIllegal;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    assert(sigaction(SIGILL, &action, &old) == 0);
    const uint64_t input[2] = {0xaabbccddeeff1122ULL, UINT64_MAX};
    uint64_t output[2] = {};
    asm volatile("movdqu (%[src]), %%xmm2\n\t"
                 ".byte 0x66,0x0f,0x78,0xc2,0x28,0x00\n\t"
                 "movdqu %%xmm2, (%[dst])"
                 : : [src] "r"(input), [dst] "r"(output) : "xmm2", "memory");
    assert(trap_count == 1);
    assert(output[0] == 0xddeeff1122ULL && output[1] == 0);
    assert(sigaction(SIGILL, &old, nullptr) == 0);
    std::puts("Darwin SIGILL recovery passed");
}
#endif

int main() {
    Context c;
    const uint8_t reported[]{0x66,0x0f,0x78,0xc2,0x28,0x00,0xc4,0xe3,0x79,0x02,0xc2,0x02};
    c.ip = reported;
    c.xmm[2] = {0xabcdef1234567890ULL, UINT64_MAX};
    assert(Emulate(c) && c.ip == reported + 6);
    assert(c.xmm[2][0] == 0x1234567890ULL && c.xmm[2][1] == 0);

    const uint8_t extended[]{0x66,0x41,0x0f,0x78,0xc2,0,0};
    c.ip = extended;
    c.xmm[10] = {UINT64_MAX, 42};
    assert(Emulate(c) && c.ip == extended + 7);
    assert(c.xmm[10][0] == UINT64_MAX && c.xmm[10][1] == 0);

    const uint8_t reg_extract[]{0x66,0x0f,0x79,0xd1};
    c.ip = reg_extract;
    c.xmm[2] = {0x1234, 99};
    c.xmm[1] = {0x0408, 0};
    assert(Emulate(c) && c.ip == reg_extract + 4 && c.xmm[2][0] == 0x23);

    const uint8_t imm_insert[]{0xf2,0x0f,0x78,0xd1,8,4};
    c.ip = imm_insert;
    c.xmm[2] = {0xffff, 0xdeadbeef};
    c.xmm[1] = {0x12, 0};
    assert(Emulate(c) && c.ip == imm_insert + 6);
    assert(c.xmm[2][0] == 0xf12f && c.xmm[2][1] == 0xdeadbeef);

    const uint8_t reg_insert[]{0xf2,0x45,0x0f,0x79,0xd1};
    c.ip = reg_insert;
    c.xmm[10] = {0xffff, 123};
    c.xmm[9] = {0xab, 0x0408};
    assert(Emulate(c) && c.ip == reg_insert + 5);
    assert(c.xmm[10][0] == 0xfabf && c.xmm[10][1] == 123);

    const uint8_t invalid[]{0x66,0x0f,0x78,0x02,8,0};
    c.ip = invalid;
    const auto before = c.xmm;
    assert(!Emulate(c) && c.ip == invalid && c.xmm == before);
    const uint8_t not_sse4a[]{0x0f,0x0b};
    c.ip = not_sse4a;
    assert(!Emulate(c) && c.ip == not_sse4a && c.xmm == before);
    std::puts("SSE4a register semantics passed");
#if defined(__APPLE__) && defined(__x86_64__)
    TestDarwinSignal();
#endif
}
