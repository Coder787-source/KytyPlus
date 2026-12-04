#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Loader::X64InstructionEmulator::Sse4a {

// Execute only valid register encodings. Read the instruction progressively, and
// do not modify architectural state until decoding and register lookup succeed.
// EXTRQ's upper 64 bits are undefined; use zero, as the existing emulator does.
// INSERTQ preserves the upper 64 bits. No GPRs, flags or upper YMM bits change.
template <class Context>
bool Emulate(Context& ctx) noexcept {
    const auto* code = reinterpret_cast<const uint8_t*>(ctx.Rip());
    if (!code || (code[0] != 0x66 && code[0] != 0xf2)) return false;
    const bool insert = code[0] == 0xf2;
    size_t pos = 1;
    uint8_t rex = 0;
    if ((code[pos] & 0xf0) == 0x40) rex = code[pos++];
    if (code[pos++] != 0x0f) return false;
    const uint8_t opcode = code[pos++];
    if (opcode != 0x78 && opcode != 0x79) return false;
    const bool register_form = opcode == 0x79;
    const uint8_t modrm = code[pos++];
    if ((modrm & 0xc0) != 0xc0) return false;
    if (!insert && !register_form && (modrm & 0x38) != 0) return false;
    const unsigned reg = ((modrm >> 3) & 7) | ((rex & 4) << 1);
    const unsigned rm = (modrm & 7) | ((rex & 1) << 3);
    auto* dst_ptr = ctx.Xmm(!insert && !register_form ? rm : reg);
    auto* src_ptr = ctx.Xmm(rm);
    if (!dst_ptr || !src_ptr) return false;
    uint64_t dst[2], src[2];
    std::memcpy(dst, dst_ptr, sizeof(dst));
    std::memcpy(src, src_ptr, sizeof(src));
    unsigned length, index;
    if (register_form) {
        const auto control = src[insert ? 1 : 0];
        length = unsigned(control & 63);
        index = unsigned((control >> 8) & 63);
    } else {
        length = code[pos++] & 63;
        index = code[pos++] & 63;
    }
    if (!length) length = 64;
    // Out-of-range combinations are architecturally undefined. Clamp to the
    // low quadword, matching the existing Kyty bit-field helpers.
    if (length > 64 - index) length = 64 - index;
    const uint64_t mask = length == 64 ? UINT64_MAX : (uint64_t{1} << length) - 1;
    if (insert) {
        dst[0] = (dst[0] & ~(mask << index)) | ((src[0] & mask) << index);
    } else {
        dst[0] = (dst[0] >> index) & mask;
        dst[1] = 0;
    }
    std::memcpy(dst_ptr, dst, sizeof(dst));
    ctx.Advance(pos);
    return true;
}

} // namespace Loader::X64InstructionEmulator::Sse4a

#if defined(__APPLE__) && defined(__x86_64__)
#include <sys/ucontext.h>

namespace Loader::X64InstructionEmulator::Sse4a {

struct DarwinContext {
    ucontext_t* native;
    [[nodiscard]] uint64_t Rip() const noexcept { return native->uc_mcontext->__ss.__rip; }
    void Advance(size_t length) noexcept { native->uc_mcontext->__ss.__rip += length; }
    [[nodiscard]] void* Xmm(unsigned index) const noexcept {
        auto& fs = native->uc_mcontext->__fs;
        switch (index) {
            case 0: return &fs.__fpu_xmm0;
            case 1: return &fs.__fpu_xmm1;
            case 2: return &fs.__fpu_xmm2;
            case 3: return &fs.__fpu_xmm3;
            case 4: return &fs.__fpu_xmm4;
            case 5: return &fs.__fpu_xmm5;
            case 6: return &fs.__fpu_xmm6;
            case 7: return &fs.__fpu_xmm7;
            case 8: return &fs.__fpu_xmm8;
            case 9: return &fs.__fpu_xmm9;
            case 10: return &fs.__fpu_xmm10;
            case 11: return &fs.__fpu_xmm11;
            case 12: return &fs.__fpu_xmm12;
            case 13: return &fs.__fpu_xmm13;
            case 14: return &fs.__fpu_xmm14;
            case 15: return &fs.__fpu_xmm15;
            default: return nullptr;
        }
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
