#include "x86_64_internal.h"

#if defined(__x86_64__)

void x64_emit_u8(X64Emitter *e, uint8_t b) {
    if (!e || e->failed) {
        return;
    }
    if (e->count >= X64_MAX_BYTES) {
        e->failed = 1;
        return;
    }
    e->bytes[e->count++] = b;
}

void x64_emit_u32(X64Emitter *e, uint32_t v) {
    x64_emit_u8(e, (uint8_t)(v & 0xFFu));
    x64_emit_u8(e, (uint8_t)((v >> 8u) & 0xFFu));
    x64_emit_u8(e, (uint8_t)((v >> 16u) & 0xFFu));
    x64_emit_u8(e, (uint8_t)((v >> 24u) & 0xFFu));
}

void x64_emit_u64(X64Emitter *e, uint64_t v) {
    x64_emit_u32(e, (uint32_t)(v & 0xFFFFFFFFu));
    x64_emit_u32(e, (uint32_t)((v >> 32u) & 0xFFFFFFFFu));
}

static void x64_emit_rex(X64Emitter *e,
                         int w,
                         unsigned reg,
                         unsigned index,
                         unsigned rm,
                         int force) {
    const uint8_t rex =
        (uint8_t)(0x40u |
                  (w ? 0x08u : 0u) |
                  (((reg >> 3u) & 1u) << 2u) |
                  (((index >> 3u) & 1u) << 1u) |
                  ((rm >> 3u) & 1u));
    if (force || rex != 0x40u) {
        x64_emit_u8(e, rex);
    }
}

static void x64_emit_modrm_reg(X64Emitter *e, unsigned reg, unsigned rm) {
    x64_emit_u8(e, (uint8_t)(0xC0u | ((reg & 7u) << 3u) | (rm & 7u)));
}

static void x64_emit_modrm_disp(X64Emitter *e,
                                unsigned reg,
                                unsigned base,
                                int32_t disp) {
    const unsigned b7 = base & 7u;
    unsigned mod;
    if (disp == 0 && b7 != 5u) {
        mod = 0u;
    } else if (disp >= -128 && disp <= 127) {
        mod = 1u;
    } else {
        mod = 2u;
    }
    x64_emit_u8(e, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | b7));
    if (b7 == 4u) {
        /* RSP / R12 requires SIB byte with no index (index=4) */
        x64_emit_u8(e, 0x24u);
    }
    if (mod == 1u) {
        x64_emit_u8(e, (uint8_t)(int8_t)disp);
    } else if (mod == 2u) {
        x64_emit_u32(e, (uint32_t)disp);
    }
}

static void x64_emit_modrm_sib_scaled(X64Emitter *e,
                                      unsigned reg,
                                      unsigned base,
                                      unsigned index,
                                      unsigned shift,
                                      int32_t disp) {
    if (index == X64_RSP || shift > 3u) {
        e->failed = 1;
        return;
    }
    const unsigned b7 = base & 7u;
    unsigned mod;
    if (disp == 0 && b7 != 5u) {
        mod = 0u;
    } else if (disp >= -128 && disp <= 127) {
        mod = 1u;
    } else {
        mod = 2u;
    }
    x64_emit_u8(e, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | 4u));
    x64_emit_u8(e, (uint8_t)((shift << 6u) | ((index & 7u) << 3u) | b7));
    if (mod == 1u) {
        x64_emit_u8(e, (uint8_t)(int8_t)disp);
    } else if (mod == 2u) {
        x64_emit_u32(e, (uint32_t)disp);
    }
}

static void x64_emit_modrm_sib(X64Emitter *e, unsigned reg, unsigned base,
                               unsigned index, int32_t disp) {
    x64_emit_modrm_sib_scaled(e, reg, base, index, 0u, disp);
}

void x64_emit_push_r64(X64Emitter *e, unsigned r) {
    x64_emit_rex(e, 0, 0, 0, r, 0);
    x64_emit_u8(e, (uint8_t)(0x50u + (r & 7u)));
}

void x64_emit_pop_r64(X64Emitter *e, unsigned r) {
    x64_emit_rex(e, 0, 0, 0, r, 0);
    x64_emit_u8(e, (uint8_t)(0x58u + (r & 7u)));
}

void x64_emit_ret(X64Emitter *e) {
    x64_emit_u8(e, 0xC3u);
}

void x64_emit_mfence(X64Emitter *e) {
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xAEu);
    x64_emit_u8(e, 0xF0u);
}

void x64_emit_pause(X64Emitter *e) {
    x64_emit_u8(e, 0xF3u);
    x64_emit_u8(e, 0x90u);
}

void x64_emit_mov_r64_r64(X64Emitter *e, unsigned dst, unsigned src) {
    if (dst == src) {
        return;
    }
    x64_emit_rex(e, 1, src, 0, dst, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_reg(e, src, dst);
}

void x64_emit_mov_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    if (dst == src) {
        return;
    }
    x64_emit_rex(e, 0, src, 0, dst, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_reg(e, src, dst);
}

void x64_emit_mov_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm) {
    x64_emit_rex(e, 0, 0, 0, dst, 0);
    x64_emit_u8(e, (uint8_t)(0xB8u + (dst & 7u)));
    x64_emit_u32(e, imm);
}

void x64_emit_mov_r64_imm64(X64Emitter *e, unsigned dst, uint64_t imm) {
    if (imm <= 0xFFFFFFFFull) {
        x64_emit_mov_r32_imm32(e, dst, (uint32_t)imm);
        return;
    }
    x64_emit_rex(e, 1, 0, 0, dst, 0);
    x64_emit_u8(e, (uint8_t)(0xB8u + (dst & 7u)));
    x64_emit_u64(e, imm);
}

void x64_emit_mov_r32_m32(X64Emitter *e, unsigned dst, unsigned base, int32_t disp) {
    x64_emit_rex(e, 0, dst, 0, base, 0);
    x64_emit_u8(e, 0x8Bu);
    x64_emit_modrm_disp(e, dst, base, disp);
}

void x64_emit_mov_r64_m64(X64Emitter *e, unsigned dst, unsigned base, int32_t disp) {
    x64_emit_rex(e, 1, dst, 0, base, 0);
    x64_emit_u8(e, 0x8Bu);
    x64_emit_modrm_disp(e, dst, base, disp);
}

void x64_emit_mov_m32_r32(X64Emitter *e, unsigned base, int32_t disp, unsigned src) {
    x64_emit_rex(e, 0, src, 0, base, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_disp(e, src, base, disp);
}

void x64_emit_mov_m64_r64(X64Emitter *e, unsigned base, int32_t disp, unsigned src) {
    x64_emit_rex(e, 1, src, 0, base, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_disp(e, src, base, disp);
}

void x64_emit_mov_m64_imm32(X64Emitter *e, unsigned base, int32_t disp, int32_t imm) {
    /* Sign-extends imm32 to 64 bits; use only for addresses < 0x80000000. */
    x64_emit_rex(e, 1, 0, 0, base, 0);
    x64_emit_u8(e, 0xC7u);
    x64_emit_modrm_disp(e, 0u, base, disp);
    x64_emit_u32(e, (uint32_t)imm);
}

void x64_emit_mov_r32_sib32(X64Emitter *e,
                            unsigned dst,
                            unsigned base,
                            unsigned index,
                            int32_t disp) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x8Bu);
    x64_emit_modrm_sib(e, dst, base, index, disp);
}

void x64_emit_mov_r64_sib64(X64Emitter *e,
                            unsigned dst,
                            unsigned base,
                            unsigned index,
                            int32_t disp) {
    x64_emit_rex(e, 1, dst, index, base, 0);
    x64_emit_u8(e, 0x8Bu);
    x64_emit_modrm_sib(e, dst, base, index, disp);
}

void x64_emit_movzx_r32_sib8(X64Emitter *e, unsigned dst, unsigned base, unsigned index) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xB6u);
    x64_emit_modrm_sib(e, dst, base, index, 0);
}

void x64_emit_movsx_r32_sib8(X64Emitter *e, unsigned dst, unsigned base, unsigned index) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xBEu);
    x64_emit_modrm_sib(e, dst, base, index, 0);
}

void x64_emit_movzx_r32_sib16(X64Emitter *e, unsigned dst, unsigned base, unsigned index) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xB7u);
    x64_emit_modrm_sib(e, dst, base, index, 0);
}

void x64_emit_movsx_r32_sib16(X64Emitter *e, unsigned dst, unsigned base, unsigned index) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xBFu);
    x64_emit_modrm_sib(e, dst, base, index, 0);
}

void x64_emit_mov_sib8_r8(X64Emitter *e, unsigned base, unsigned index, unsigned src) {
    x64_emit_rex(e, 0, src, index, base, src >= 4u);
    x64_emit_u8(e, 0x88u);
    x64_emit_modrm_sib(e, src, base, index, 0);
}

void x64_emit_mov_sib16_r16(X64Emitter *e, unsigned base, unsigned index, unsigned src) {
    x64_emit_u8(e, 0x66u);
    x64_emit_rex(e, 0, src, index, base, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_sib(e, src, base, index, 0);
}

void x64_emit_mov_sib32_r32(X64Emitter *e, unsigned base, unsigned index, unsigned src) {
    x64_emit_rex(e, 0, src, index, base, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_sib(e, src, base, index, 0);
}

void x64_emit_mov_sib64_r64(X64Emitter *e, unsigned base, unsigned index, unsigned src) {
    x64_emit_rex(e, 1, src, index, base, 0);
    x64_emit_u8(e, 0x89u);
    x64_emit_modrm_sib(e, src, base, index, 0);
}

void x64_emit_cmp_sib32_r32(X64Emitter *e,
                            unsigned base,
                            unsigned index,
                            int32_t disp,
                            unsigned reg) {
    /* CMP [base + index + disp], r32  (39 /r) */
    x64_emit_rex(e, 0, reg, index, base, 0);
    x64_emit_u8(e, 0x39u);
    x64_emit_modrm_sib(e, reg, base, index, disp);
}

void x64_emit_movzx_r32_r8(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_rex(e, 0, dst, 0, src, src >= 4u);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xB6u);
    x64_emit_modrm_reg(e, dst, src);
}

void x64_emit_movsx_r32_r8(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_rex(e, 0, dst, 0, src, src >= 4u);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xBEu);
    x64_emit_modrm_reg(e, dst, src);
}

void x64_emit_movsx_r32_r16(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_rex(e, 0, dst, 0, src, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xBFu);
    x64_emit_modrm_reg(e, dst, src);
}

void x64_emit_lea_r32_disp(X64Emitter *e, unsigned dst, unsigned base, int32_t disp) {
    x64_emit_rex(e, 0, dst, 0, base, 0);
    x64_emit_u8(e, 0x8Du);
    x64_emit_modrm_disp(e, dst, base, disp);
}

void x64_emit_lea_r32_sib(X64Emitter *e,
                          unsigned dst,
                          unsigned base,
                          unsigned index,
                          unsigned shift,
                          int32_t disp) {
    x64_emit_rex(e, 0, dst, index, base, 0);
    x64_emit_u8(e, 0x8Du);
    x64_emit_modrm_sib_scaled(e, dst, base, index, shift, disp);
}

static void x64_emit_alu_rr(X64Emitter *e, uint8_t op, unsigned dst, unsigned src) {
    /* op r/m32, r32 */
    x64_emit_rex(e, 0, src, 0, dst, 0);
    x64_emit_u8(e, op);
    x64_emit_modrm_reg(e, src, dst);
}

void x64_emit_add_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_alu_rr(e, 0x01u, dst, src);
}

void x64_emit_sub_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_alu_rr(e, 0x29u, dst, src);
}

void x64_emit_cmp_r32_r32(X64Emitter *e, unsigned lhs, unsigned rhs) {
    x64_emit_alu_rr(e, 0x39u, lhs, rhs);
}

void x64_emit_and_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_alu_rr(e, 0x21u, dst, src);
}

void x64_emit_or_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_alu_rr(e, 0x09u, dst, src);
}

void x64_emit_xor_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_alu_rr(e, 0x31u, dst, src);
}

void x64_emit_test_r32_r32(X64Emitter *e, unsigned lhs, unsigned rhs) {
    x64_emit_alu_rr(e, 0x85u, lhs, rhs);
}

void x64_emit_test_r64_r64(X64Emitter *e, unsigned lhs, unsigned rhs) {
    x64_emit_rex(e, 1, rhs, 0, lhs, 0);
    x64_emit_u8(e, 0x85u);
    x64_emit_modrm_reg(e, rhs, lhs);
}

void x64_emit_imul_r32_r32(X64Emitter *e, unsigned dst, unsigned src) {
    x64_emit_rex(e, 0, dst, 0, src, 0);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, 0xAFu);
    x64_emit_modrm_reg(e, dst, src);
}

void x64_emit_not_r32(X64Emitter *e, unsigned r) {
    x64_emit_rex(e, 0, 0, 0, r, 0);
    x64_emit_u8(e, 0xF7u);
    x64_emit_modrm_reg(e, 2u, r);
}

void x64_emit_div_r32(X64Emitter *e, unsigned divisor_reg) {
    x64_emit_rex(e, 0, 0, 0, divisor_reg, 0);
    x64_emit_u8(e, 0xF7u);
    x64_emit_modrm_reg(e, 6u, divisor_reg);
}

static void x64_emit_alu_ri(X64Emitter *e,
                            int w,
                            unsigned op_ext,
                            unsigned dst,
                            int32_t imm) {
    x64_emit_rex(e, w, 0, 0, dst, 0);
    if (imm >= -128 && imm <= 127) {
        x64_emit_u8(e, 0x83u);
        x64_emit_modrm_reg(e, op_ext, dst);
        x64_emit_u8(e, (uint8_t)(int8_t)imm);
    } else {
        x64_emit_u8(e, 0x81u);
        x64_emit_modrm_reg(e, op_ext, dst);
        x64_emit_u32(e, (uint32_t)imm);
    }
}

void x64_emit_add_r64_imm32(X64Emitter *e, unsigned dst, int32_t imm) {
    x64_emit_alu_ri(e, 1, 0u, dst, imm);
}

void x64_emit_sub_r64_imm32(X64Emitter *e, unsigned dst, int32_t imm) {
    x64_emit_alu_ri(e, 1, 5u, dst, imm);
}

void x64_emit_add_r32_imm32(X64Emitter *e, unsigned dst, int32_t imm) {
    x64_emit_alu_ri(e, 0, 0u, dst, imm);
}

void x64_emit_sub_r32_imm32(X64Emitter *e, unsigned dst, int32_t imm) {
    x64_emit_alu_ri(e, 0, 5u, dst, imm);
}

void x64_emit_cmp_r32_imm32(X64Emitter *e, unsigned lhs, int32_t imm) {
    x64_emit_alu_ri(e, 0, 7u, lhs, imm);
}

void x64_emit_and_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm) {
    x64_emit_alu_ri(e, 0, 4u, dst, (int32_t)imm);
}

void x64_emit_or_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm) {
    x64_emit_alu_ri(e, 0, 1u, dst, (int32_t)imm);
}

void x64_emit_xor_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm) {
    x64_emit_alu_ri(e, 0, 6u, dst, (int32_t)imm);
}

void x64_emit_test_r32_imm32(X64Emitter *e, unsigned lhs, uint32_t imm) {
    x64_emit_rex(e, 0, 0, 0, lhs, 0);
    x64_emit_u8(e, 0xF7u);
    x64_emit_modrm_reg(e, 0u, lhs);
    x64_emit_u32(e, imm);
}

void x64_emit_test_r8_imm8(X64Emitter *e, unsigned lhs, uint8_t imm) {
    x64_emit_rex(e, 0, 0, 0, lhs, lhs >= 4u);
    x64_emit_u8(e, 0xF6u);
    x64_emit_modrm_reg(e, 0u, lhs);
    x64_emit_u8(e, imm);
}

void x64_emit_shift_r32_imm8(X64Emitter *e,
                             unsigned op_ext,
                             unsigned dst,
                             uint8_t count) {
    count &= 31u;
    if (count == 0u) {
        return;
    }
    x64_emit_rex(e, 0, 0, 0, dst, 0);
    if (count == 1u) {
        x64_emit_u8(e, 0xD1u);
        x64_emit_modrm_reg(e, op_ext, dst);
    } else {
        x64_emit_u8(e, 0xC1u);
        x64_emit_modrm_reg(e, op_ext, dst);
        x64_emit_u8(e, count);
    }
}

void x64_emit_shift_r32_cl(X64Emitter *e, unsigned op_ext, unsigned dst) {
    x64_emit_rex(e, 0, 0, 0, dst, 0);
    x64_emit_u8(e, 0xD3u);
    x64_emit_modrm_reg(e, op_ext, dst);
}

void x64_emit_shr_r64_imm8(X64Emitter *e, unsigned dst, uint8_t count) {
    count &= 63u;
    if (count == 0u) {
        return;
    }
    x64_emit_rex(e, 1, 0, 0, dst, 0);
    x64_emit_u8(e, 0xC1u);
    x64_emit_modrm_reg(e, 5u, dst);
    x64_emit_u8(e, count);
}

void x64_emit_setcc(X64Emitter *e, unsigned cc, unsigned dst_r8) {
    x64_emit_rex(e, 0, 0, 0, dst_r8, dst_r8 >= 4u);
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, (uint8_t)(0x90u | (cc & 0xFu)));
    x64_emit_modrm_reg(e, 0u, dst_r8);
}

size_t x64_emit_jmp_rel32(X64Emitter *e) {
    x64_emit_u8(e, 0xE9u);
    const size_t disp_off = e->count;
    x64_emit_u32(e, 0u);
    return disp_off;
}

size_t x64_emit_jcc_rel32(X64Emitter *e, unsigned cc) {
    x64_emit_u8(e, 0x0Fu);
    x64_emit_u8(e, (uint8_t)(0x80u | (cc & 0xFu)));
    const size_t disp_off = e->count;
    x64_emit_u32(e, 0u);
    return disp_off;
}

void x64_patch_rel32_to(X64Emitter *e, size_t disp_offset, size_t target_offset) {
    if (!e || e->failed || disp_offset + 4u > e->count) {
        if (e) {
            e->failed = 1;
        }
        return;
    }
    const int64_t rel = (int64_t)target_offset - (int64_t)(disp_offset + 4u);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        e->failed = 1;
        return;
    }
    const uint32_t v = (uint32_t)(int32_t)rel;
    e->bytes[disp_offset + 0u] = (uint8_t)(v & 0xFFu);
    e->bytes[disp_offset + 1u] = (uint8_t)((v >> 8u) & 0xFFu);
    e->bytes[disp_offset + 2u] = (uint8_t)((v >> 16u) & 0xFFu);
    e->bytes[disp_offset + 3u] = (uint8_t)((v >> 24u) & 0xFFu);
}

void x64_emit_jmp_to(X64Emitter *e, size_t target_offset) {
    const size_t disp = x64_emit_jmp_rel32(e);
    x64_patch_rel32_to(e, disp, target_offset);
}

void x64_emit_jcc_to(X64Emitter *e, unsigned cc, size_t target_offset) {
    const size_t disp = x64_emit_jcc_rel32(e, cc);
    x64_patch_rel32_to(e, disp, target_offset);
}

void x64_emit_call_r64(X64Emitter *e, unsigned r) {
    x64_emit_rex(e, 0, 0, 0, r, 0);
    x64_emit_u8(e, 0xFFu);
    x64_emit_modrm_reg(e, 2u, r);
}

void x64_emit_jmp_r64(X64Emitter *e, unsigned r) {
    x64_emit_rex(e, 0, 0, 0, r, 0);
    x64_emit_u8(e, 0xFFu);
    x64_emit_modrm_reg(e, 4u, r);
}

void x64_emit_function_address(X64Emitter *e,
                               unsigned rd,
                               const void *representation,
                               size_t representation_size) {
    uint64_t address = 0u;
    if (!representation || representation_size > sizeof(address)) {
        e->failed = 1;
        return;
    }
    memcpy(&address, representation, representation_size);
    x64_emit_mov_r64_imm64(e, rd, address);
}

void x64_add_fixup(X64Emitter *e,
                   X64FixupTargetKind target_kind,
                   size_t disp_offset,
                   uint32_t target_index) {
    if (!e || e->failed) {
        return;
    }
    if (e->fixup_count >= X64_MAX_FIXUPS) {
        e->failed = 1;
        return;
    }
    X64Rel32Fixup *fx = &e->fixups[e->fixup_count++];
    fx->target_kind = target_kind;
    fx->disp_offset = disp_offset;
    fx->target_index = target_index;
}

void x64_apply_fixups(X64Emitter *e,
                      const size_t *op_offsets,
                      uint32_t op_count,
                      size_t exit_offset) {
    if (!e || !op_offsets) {
        if (e) {
            e->failed = 1;
        }
        return;
    }
    for (size_t i = 0u; i < e->fixup_count && !e->failed; i++) {
        const X64Rel32Fixup *fx = &e->fixups[i];
        size_t target = 0u;
        switch (fx->target_kind) {
            case X64_FIXUP_TARGET_OP:
                if (fx->target_index >= op_count) {
                    e->failed = 1;
                    return;
                }
                target = op_offsets[fx->target_index];
                break;
            case X64_FIXUP_TARGET_EXIT:
                target = exit_offset;
                break;
            case X64_FIXUP_TARGET_STUB:
                if (fx->target_index >= e->stub_count) {
                    e->failed = 1;
                    return;
                }
                target = e->stub_offsets[fx->target_index];
                break;
            default:
                e->failed = 1;
                return;
        }
        x64_patch_rel32_to(e, fx->disp_offset, target);
    }
}

int x64_guest_reg_valid(unsigned guest_reg) {
    return guest_reg < REG_COUNT;
}

int32_t x64_reg_offset(unsigned guest_reg) {
    return (int32_t)(offsetof(VCPU, regs) + (size_t)guest_reg * sizeof(uint32_t));
}

unsigned x64_slot_host_reg(uint32_t slot) {
    static const uint8_t regs[X64_MAX_CACHED_REGS] = {
        X64_R15, X64_R10, X64_R11, X64_R9
    };
    return slot < X64_MAX_CACHED_REGS ? regs[slot] : 0xFFu;
}

unsigned x64_cached_host_reg(const X64Emitter *e, unsigned guest_reg) {
    if (guest_reg < REG_COUNT) {
        const int8_t slot = e->reg_cache.guest_to_slot[guest_reg];
        if (slot >= 0) {
            return x64_slot_host_reg((uint32_t)slot);
        }
    }
    return 0xFFu;
}

unsigned x64_read_guest_reg(X64Emitter *e,
                            unsigned guest_reg,
                            unsigned scratch_reg) {
    const unsigned cached = x64_cached_host_reg(e, guest_reg);
    if (cached != 0xFFu) {
        return cached;
    }
    x64_emit_mov_r32_m32(e, scratch_reg, X64_RBX, x64_reg_offset(guest_reg));
    return scratch_reg;
}

unsigned x64_dest_host_reg(const X64Emitter *e,
                           unsigned guest_reg,
                           unsigned scratch_reg) {
    const unsigned cached = x64_cached_host_reg(e, guest_reg);
    return cached != 0xFFu ? cached : scratch_reg;
}

void x64_commit_guest_reg(X64Emitter *e, unsigned guest_reg, unsigned src_reg) {
    const unsigned cached = x64_cached_host_reg(e, guest_reg);
    if (cached != 0xFFu) {
        if (cached != src_reg) {
            x64_emit_mov_r32_r32(e, cached, src_reg);
        }
        return;
    }
    x64_emit_mov_m32_r32(e, X64_RBX, x64_reg_offset(guest_reg), src_reg);
}

void x64_emit_load_cached_regs(X64Emitter *e) {
    for (uint32_t s = 0u; s < e->reg_cache.count; s++) {
        const unsigned g = e->reg_cache.slot_guest[s];
        x64_emit_mov_r32_m32(e, x64_slot_host_reg(s), X64_RBX,
                             x64_reg_offset(g));
    }
}

void x64_emit_flush_dirty_regs(X64Emitter *e) {
    for (uint32_t s = 0u; s < e->reg_cache.count; s++) {
        if (e->reg_cache.slot_written[s]) {
            const unsigned g = e->reg_cache.slot_guest[s];
            x64_emit_mov_m32_r32(e, X64_RBX, x64_reg_offset(g),
                                 x64_slot_host_reg(s));
        }
    }
}

void x64_emit_reload_caller_saved_cached_regs(X64Emitter *e) {
    /* Slot 0 is R15 (callee-saved); slots 1..3 (R10, R11, R9) are caller-saved. */
    for (uint32_t s = 1u; s < e->reg_cache.count; s++) {
        const unsigned g = e->reg_cache.slot_guest[s];
        x64_emit_mov_r32_m32(e, x64_slot_host_reg(s), X64_RBX,
                             x64_reg_offset(g));
    }
}

void x64_emit_flush_pending_ops(X64Emitter *e) {
    if (e->pending_ops != 0u) {
        /* LEA preserves EFLAGS completely! */
        x64_emit_lea_r32_disp(e, X64_R13, X64_R13, (int32_t)e->pending_ops);
        e->pending_ops = 0u;
    }
}

void x64_emit_guest_position_raw(X64Emitter *e,
                                 vm_addr_t op_ip,
                                 vm_addr_t next_ip) {
    /* Use RAX zero-extended 32-bit loads so high 32 bits of size_t are always 0,
     * even for addresses >= 0x80000000. */
    x64_emit_mov_r32_imm32(e, X64_RAX, op_ip);
    x64_emit_mov_m64_r64(e, X64_RBX, (int32_t)offsetof(VCPU, last_ip), X64_RAX);
    x64_emit_mov_r32_imm32(e, X64_RAX, next_ip);
    x64_emit_mov_m64_r64(e, X64_RBX, (int32_t)offsetof(VCPU, ip), X64_RAX);
}

void x64_emit_guest_position(X64Emitter *e, const VM_DecodedOp *op) {
    x64_emit_guest_position_raw(e, op->ip,
                                op->ip + (vm_addr_t)sizeof(uint64_t));
}

/*
 * Materialize CF/ZF/SF/OF from live x86-64 EFLAGS into VCPU::flags while
 * preserving PF, AF, and bits 6..31. Clobbers RAX, RCX, RDX, R8.
 */
void x64_emit_arithmetic_flags(X64Emitter *e) {
    if (e->omit_flags) {
        return;
    }
    x64_emit_setcc(e, X64_CC_C, X64_RAX);
    x64_emit_setcc(e, X64_CC_Z, X64_RCX);
    x64_emit_setcc(e, X64_CC_S, X64_RDX);
    x64_emit_setcc(e, X64_CC_O, X64_R8);
    x64_emit_movzx_r32_r8(e, X64_RAX, X64_RAX);
    x64_emit_movzx_r32_r8(e, X64_RCX, X64_RCX);
    x64_emit_shift_r32_imm8(e, 4u, X64_RCX, 3u); /* ZF << 3 */
    x64_emit_movzx_r32_r8(e, X64_RDX, X64_RDX);
    x64_emit_shift_r32_imm8(e, 4u, X64_RDX, 4u); /* SF << 4 */
    x64_emit_movzx_r32_r8(e, X64_R8, X64_R8);
    x64_emit_shift_r32_imm8(e, 4u, X64_R8, 5u);  /* OF << 5 */
    x64_emit_or_r32_r32(e, X64_RAX, X64_RCX);
    x64_emit_or_r32_r32(e, X64_RDX, X64_R8);
    x64_emit_or_r32_r32(e, X64_RAX, X64_RDX);
    x64_emit_mov_r32_m32(e, X64_RCX, X64_RBX, (int32_t)offsetof(VCPU, flags));
    x64_emit_and_r32_imm32(e, X64_RCX,
                           ~(uint32_t)(FLAG_CF | FLAG_ZF | FLAG_SF | FLAG_OF));
    x64_emit_or_r32_r32(e, X64_RCX, X64_RAX);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, flags), X64_RCX);
}

/*
 * Materialize ZF/SF from result_reg and clear CF/OF while preserving all other
 * bits of VCPU::flags. Does not clobber result_reg if it is a cached reg or RDI.
 * Clobbers RAX, RCX, RDX.
 */
void x64_emit_logic_flags(X64Emitter *e, unsigned result_reg) {
    if (e->omit_flags) {
        return;
    }
    x64_emit_test_r32_r32(e, result_reg, result_reg);
    x64_emit_setcc(e, X64_CC_Z, X64_RAX);
    x64_emit_setcc(e, X64_CC_S, X64_RCX);
    x64_emit_movzx_r32_r8(e, X64_RAX, X64_RAX);
    x64_emit_shift_r32_imm8(e, 4u, X64_RAX, 3u); /* ZF << 3 */
    x64_emit_movzx_r32_r8(e, X64_RCX, X64_RCX);
    x64_emit_shift_r32_imm8(e, 4u, X64_RCX, 4u); /* SF << 4 */
    x64_emit_or_r32_r32(e, X64_RAX, X64_RCX);
    x64_emit_mov_r32_m32(e, X64_RDX, X64_RBX, (int32_t)offsetof(VCPU, flags));
    x64_emit_and_r32_imm32(e, X64_RDX,
                           ~(uint32_t)(FLAG_CF | FLAG_ZF | FLAG_SF | FLAG_OF));
    x64_emit_or_r32_r32(e, X64_RDX, X64_RAX);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, flags), X64_RDX);
}

/*
 * Either chain directly via ctx->dispatch or store last_ip/ip and jump to
 * exit_to_c. Caller must have already flushed dirty cached registers.
 * Target IP is in target_reg (32-bit zero-extended into 64-bit).
 */
void x64_emit_chain_reg_no_flush(X64Emitter *e,
                                 unsigned target_reg,
                                 vm_addr_t last_ip) {
    x64_emit_mov_r32_r32(e, X64_RDI, target_reg);

    x64_emit_cmp_r32_imm32(e, X64_R13, (int32_t)VM_JIT_NATIVE_LOOP_BUDGET);
    const size_t budget_miss = x64_emit_jcc_rel32(e, X64_CC_NC); /* jae */

    /* ((target_ip >> 3) & MASK) * 16 == (target_ip & (MASK << 3)) * 2. */
    _Static_assert(sizeof(VmJitDispatchEntry) == 16u, "dispatch entry size");
    x64_emit_mov_r32_r32(e, X64_RCX, X64_RDI);
    x64_emit_and_r32_imm32(e, X64_RCX, VM_JIT_DISPATCH_MASK << 3u);
    x64_emit_add_r32_r32(e, X64_RCX, X64_RCX);

    x64_emit_cmp_sib32_r32(e, X64_R14, X64_RCX,
                           (int32_t)VM_JIT_CTX_DISPATCH_OFFSET, X64_RDI);
    const size_t tag_miss = x64_emit_jcc_rel32(e, X64_CC_NZ);
    x64_emit_mov_r64_sib64(e, X64_RAX, X64_R14, X64_RCX,
                           (int32_t)(VM_JIT_CTX_DISPATCH_OFFSET + 8u));
    x64_emit_jmp_r64(e, X64_RAX);

    const size_t miss_off = e->count;
    x64_patch_rel32_to(e, budget_miss, miss_off);
    x64_patch_rel32_to(e, tag_miss, miss_off);

    x64_emit_mov_r32_imm32(e, X64_RAX, last_ip);
    x64_emit_mov_m64_r64(e, X64_RBX, (int32_t)offsetof(VCPU, last_ip), X64_RAX);
    /* RDI was written as 32-bit so upper 32 bits are 0. */
    x64_emit_mov_m64_r64(e, X64_RBX, (int32_t)offsetof(VCPU, ip), X64_RDI);
    const size_t exit_br = x64_emit_jmp_rel32(e);
    x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
}

void x64_emit_chain_reg(X64Emitter *e, unsigned target_reg, vm_addr_t last_ip) {
    x64_emit_mov_r32_r32(e, X64_RDI, target_reg);
    x64_emit_flush_dirty_regs(e);
    x64_emit_chain_reg_no_flush(e, X64_RDI, last_ip);
}

void x64_emit_chain_const(X64Emitter *e, vm_addr_t target_ip, vm_addr_t last_ip) {
    x64_emit_flush_dirty_regs(e);
    if (target_ip != UINT32_MAX) {
        const uint32_t index = (target_ip >> 3u) & VM_JIT_DISPATCH_MASK;
        const int32_t slot = (int32_t)(VM_JIT_CTX_DISPATCH_OFFSET +
                                     index * sizeof(VmJitDispatchEntry));

        x64_emit_cmp_r32_imm32(e, X64_R13, (int32_t)VM_JIT_NATIVE_LOOP_BUDGET);
        const size_t budget_miss = x64_emit_jcc_rel32(e, X64_CC_NC);
        /* CMP dword ptr [r14 + slot.start_ip], target_ip. The slot is known
         * when compiling the branch; its tag still guards aliasing/eviction. */
        x64_emit_rex(e, 0, 0, 0, X64_R14, 0);
        x64_emit_u8(e, 0x81u);
        x64_emit_modrm_disp(e, 7u, X64_R14,
                            slot + (int32_t)offsetof(VmJitDispatchEntry, start_ip));
        x64_emit_u32(e, target_ip);
        const size_t tag_miss = x64_emit_jcc_rel32(e, X64_CC_NZ);
        /* JMP qword ptr [r14 + slot.chain_entry]. */
        x64_emit_rex(e, 0, 0, 0, X64_R14, 0);
        x64_emit_u8(e, 0xFFu);
        x64_emit_modrm_disp(e, 4u, X64_R14,
                            slot + (int32_t)offsetof(VmJitDispatchEntry, chain_entry));

        x64_patch_rel32_to(e, budget_miss, e->count);
        x64_patch_rel32_to(e, tag_miss, e->count);
    }
    x64_emit_guest_position_raw(e, last_ip, target_ip);
    const size_t exit_br = x64_emit_jmp_rel32(e);
    x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
}

uint32_t x64_add_stub(X64Emitter *e, const X64ColdStub *stub) {
    if (!e || !stub || e->failed) {
        return 0u;
    }
    if (e->stub_count >= X64_MAX_STUBS) {
        e->failed = 1;
        return 0u;
    }
    const uint32_t idx = (uint32_t)e->stub_count++;
    e->stubs[idx] = *stub;
    return idx;
}

int x64_is_conditional_branch(uint8_t op) {
    switch (op) {
        case OP_JZ:
        case OP_JNZ:
        case OP_JC:
        case OP_JNC:
        case OP_JG:
        case OP_JGE:
        case OP_JL:
        case OP_JLE:
        case OP_RJZ:
        case OP_RJNZ:
        case OP_RJC:
        case OP_RJNC:
        case OP_RJG:
        case OP_RJGE:
        case OP_RJL:
        case OP_RJLE:
            return 1;
        default:
            return 0;
    }
}

int x64_is_branch(uint8_t op) {
    return op == OP_JMP || op == OP_RJMP || x64_is_conditional_branch(op);
}

vm_addr_t x64_relative_target(const VM_DecodedOp *op) {
    const int64_t target = (int64_t)op->ip + (int64_t)op->imm;
    return (vm_addr_t)target;
}

int x64_direct_branch_target(const VM_DecodedOp *op, vm_addr_t *target) {
    if (!op || !target) {
        return 0;
    }
    switch (op->op) {
        case OP_JMP:
        case OP_JZ:
        case OP_JNZ:
        case OP_JC:
        case OP_JNC:
        case OP_JG:
        case OP_JGE:
        case OP_JL:
        case OP_JLE:
            *target = (vm_addr_t)op->imm;
            return 1;
        case OP_RJMP:
        case OP_RJZ:
        case OP_RJNZ:
        case OP_RJC:
        case OP_RJNC:
        case OP_RJG:
        case OP_RJGE:
        case OP_RJL:
        case OP_RJLE:
            *target = x64_relative_target(op);
            return 1;
        default:
            return 0;
    }
}

int x64_find_block_target(const VmJitBlock *block,
                          vm_addr_t target,
                          uint32_t *target_index) {
    if (!block || !target_index) {
        return 0;
    }
    for (uint32_t i = 0u; i < block->count; ++i) {
        if (block->ops[i].ip == target) {
            *target_index = i;
            return 1;
        }
    }
    return 0;
}

unsigned x64_fused_cc(uint8_t branch_op) {
    switch (branch_op) {
        case OP_JZ:
        case OP_RJZ:
            return X64_CC_Z;
        case OP_JNZ:
        case OP_RJNZ:
            return X64_CC_NZ;
        case OP_JC:
        case OP_RJC:
            return X64_CC_C;
        case OP_JNC:
        case OP_RJNC:
            return X64_CC_NC;
        case OP_JG:
        case OP_RJG:
            return X64_CC_G;
        case OP_JGE:
        case OP_RJGE:
            return X64_CC_GE;
        case OP_JL:
        case OP_RJL:
            return X64_CC_L;
        case OP_JLE:
        case OP_RJLE:
            return X64_CC_LE;
        default:
            return 0xFFu;
    }
}

/*
 * Emit a Jcc rel32 testing VCPU::flags. Returns disp_offset to patch/fixup.
 */
size_t x64_emit_flags_jcc(X64Emitter *e, uint8_t branch_op, int invert) {
    x64_emit_mov_r32_m32(e, X64_RAX, X64_RBX, (int32_t)offsetof(VCPU, flags));
    unsigned cc;

    switch (branch_op) {
        case OP_JZ:
        case OP_RJZ:
            x64_emit_test_r32_imm32(e, X64_RAX, FLAG_ZF);
            cc = invert ? X64_CC_Z : X64_CC_NZ;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JNZ:
        case OP_RJNZ:
            x64_emit_test_r32_imm32(e, X64_RAX, FLAG_ZF);
            cc = invert ? X64_CC_NZ : X64_CC_Z;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JC:
        case OP_RJC:
            x64_emit_test_r32_imm32(e, X64_RAX, FLAG_CF);
            cc = invert ? X64_CC_Z : X64_CC_NZ;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JNC:
        case OP_RJNC:
            x64_emit_test_r32_imm32(e, X64_RAX, FLAG_CF);
            cc = invert ? X64_CC_NZ : X64_CC_Z;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JGE:
        case OP_RJGE:
            /* SF == OF -> bit 4 of (flags ^ (flags >> 1)) is 0 */
            x64_emit_mov_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_shift_r32_imm8(e, 5u, X64_RCX, 1u);
            x64_emit_xor_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_test_r32_imm32(e, X64_RCX, FLAG_SF);
            cc = invert ? X64_CC_NZ : X64_CC_Z;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JL:
        case OP_RJL:
            x64_emit_mov_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_shift_r32_imm8(e, 5u, X64_RCX, 1u);
            x64_emit_xor_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_test_r32_imm32(e, X64_RCX, FLAG_SF);
            cc = invert ? X64_CC_Z : X64_CC_NZ;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JG:
        case OP_RJG:
            /* ((flags & ZF) | ((flags ^ (flags >> 1)) & SF)) == 0 */
            x64_emit_mov_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_shift_r32_imm8(e, 5u, X64_RCX, 1u);
            x64_emit_xor_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_and_r32_imm32(e, X64_RCX, FLAG_SF);
            x64_emit_and_r32_imm32(e, X64_RAX, FLAG_ZF);
            x64_emit_or_r32_r32(e, X64_RCX, X64_RAX);
            cc = invert ? X64_CC_NZ : X64_CC_Z;
            return x64_emit_jcc_rel32(e, cc);

        case OP_JLE:
        case OP_RJLE:
            x64_emit_mov_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_shift_r32_imm8(e, 5u, X64_RCX, 1u);
            x64_emit_xor_r32_r32(e, X64_RCX, X64_RAX);
            x64_emit_and_r32_imm32(e, X64_RCX, FLAG_SF);
            x64_emit_and_r32_imm32(e, X64_RAX, FLAG_ZF);
            x64_emit_or_r32_r32(e, X64_RCX, X64_RAX);
            cc = invert ? X64_CC_Z : X64_CC_NZ;
            return x64_emit_jcc_rel32(e, cc);

        default:
            e->failed = 1;
            return 0u;
    }
}

#endif /* __x86_64__ */
