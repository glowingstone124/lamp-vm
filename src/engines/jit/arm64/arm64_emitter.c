#include "arm64_internal.h"

#if defined(__aarch64__)

void a64_emit(A64Emitter *emitter, uint32_t word) {
    if (!emitter || emitter->failed) {
        return;
    }
    if (emitter->count >= A64_MAX_WORDS) {
        emitter->failed = 1;
        return;
    }
    emitter->words[emitter->count++] = word;
}

void a64_emit_stp_pre(A64Emitter *emitter,
                      unsigned rt,
                      unsigned rt2,
                      unsigned rn,
                      int byte_offset) {
    const int scaled = byte_offset / 8;
    if ((byte_offset % 8) != 0 || scaled < -64 || scaled > 63 ||
        rt > 31u || rt2 > 31u || rn > 31u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xA9800000u |
             (((uint32_t)scaled & 0x7Fu) << 15u) |
             ((uint32_t)rt2 << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_ldp_post(A64Emitter *emitter,
                       unsigned rt,
                       unsigned rt2,
                       unsigned rn,
                       int byte_offset) {
    const int scaled = byte_offset / 8;
    if ((byte_offset % 8) != 0 || scaled < -64 || scaled > 63 ||
        rt > 31u || rt2 > 31u || rn > 31u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xA8C00000u |
             (((uint32_t)scaled & 0x7Fu) << 15u) |
             ((uint32_t)rt2 << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_mov_x(A64Emitter *emitter, unsigned rd, unsigned rm) {
    if (rd > 30u || rm > 30u) {
        emitter->failed = 1;
        return;
    }
    if (rd == rm) {
        return;
    }
    a64_emit(emitter,
             0xAA0003E0u | ((uint32_t)rm << 16u) | (uint32_t)rd);
}

void a64_emit_mov_w(A64Emitter *emitter, unsigned rd, unsigned rm) {
    if (rd > 30u || rm > 30u) {
        emitter->failed = 1;
        return;
    }
    if (rd == rm) {
        return;
    }
    a64_emit(emitter,
             0x2A0003E0u | ((uint32_t)rm << 16u) | (uint32_t)rd);
}

void a64_emit_mov_w_imm(A64Emitter *emitter, unsigned rd, uint32_t value) {
    if (rd > 30u) {
        emitter->failed = 1;
        return;
    }
    if ((value >> 16u) == 0u) {
        a64_emit(emitter,
                 0x52800000u | ((value & 0xFFFFu) << 5u) | (uint32_t)rd);
        return;
    }
    if ((value & 0xFFFFu) == 0u) {
        a64_emit(emitter,
                 0x52A00000u | (((value >> 16u) & 0xFFFFu) << 5u) |
                 (uint32_t)rd);
        return;
    }
    if ((~value >> 16u) == 0u) {
        a64_emit(emitter,
                 0x12800000u | (((~value) & 0xFFFFu) << 5u) | (uint32_t)rd);
        return;
    }
    if ((~value & 0xFFFFu) == 0u) {
        a64_emit(emitter,
                 0x12A00000u | ((((~value) >> 16u) & 0xFFFFu) << 5u) |
                 (uint32_t)rd);
        return;
    }
    a64_emit(emitter,
             0x52800000u | ((value & 0xFFFFu) << 5u) | (uint32_t)rd);
    a64_emit(emitter,
             0x72A00000u | (((value >> 16u) & 0xFFFFu) << 5u) |
             (uint32_t)rd);
}

void a64_emit_mov_x_imm(A64Emitter *emitter, unsigned rd, uint64_t value) {
    int emitted = 0;
    if (rd > 30u) {
        emitter->failed = 1;
        return;
    }
    if (value == 0u) {
        a64_emit(emitter, 0xD2800000u | (uint32_t)rd);
        return;
    }
    for (unsigned hw = 0u; hw < 4u; hw++) {
        const uint32_t chunk = (uint32_t)((value >> (hw * 16u)) & 0xFFFFu);
        if (chunk == 0u) {
            continue;
        }
        if (!emitted) {
            a64_emit(emitter,
                     0xD2800000u | (hw << 21u) | (chunk << 5u) | (uint32_t)rd);
            emitted = 1;
        } else {
            a64_emit(emitter,
                     0xF2800000u | (hw << 21u) | (chunk << 5u) | (uint32_t)rd);
        }
    }
}

void a64_emit_ldr_w(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset) {
    if (rt > 30u || rn > 30u || (byte_offset & 3u) != 0u ||
        byte_offset / 4u > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xB9400000u |
             ((uint32_t)(byte_offset / 4u) << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_ldr_x(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset) {
    if (rt > 30u || rn > 30u || (byte_offset & 7u) != 0u ||
        byte_offset / 8u > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xF9400000u |
             ((uint32_t)(byte_offset / 8u) << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_str_w(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset) {
    if (rt > 30u || rn > 30u || (byte_offset & 3u) != 0u ||
        byte_offset / 4u > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xB9000000u |
             ((uint32_t)(byte_offset / 4u) << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_str_x(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset) {
    if (rt > 30u || rn > 30u || (byte_offset & 7u) != 0u ||
        byte_offset / 8u > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0xF9000000u |
             ((uint32_t)(byte_offset / 8u) << 10u) |
             ((uint32_t)rn << 5u) |
             (uint32_t)rt);
}

void a64_emit_ldrb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x38604800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_ldrsb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x38E04800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_ldrh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x78604800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_ldrsh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x78E04800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_ldr_w_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0xB8604800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_ldr_x_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0xF8604800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_strb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x38204800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_strh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0x78204800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_str_w_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0xB8204800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_str_x_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm) {
    a64_emit(emitter, 0xF8204800u | (rm << 16u) | (rn << 5u) | rt);
}

void a64_emit_add_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x0B000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_sub_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x4B000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_add_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12) {
    if (rd > 30u || rn > 30u || imm12 > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x11000000u | (imm12 << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_adds_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12) {
    if (rd > 31u || rn > 30u || imm12 > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x31000000u | (imm12 << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_sub_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12) {
    if (rd > 30u || rn > 30u || imm12 > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x51000000u | (imm12 << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_subs_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12) {
    if (rd > 31u || rn > 30u || imm12 > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x71000000u | (imm12 << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_add_x_imm12_lsl12(A64Emitter *emitter,
                                unsigned rd,
                                unsigned rn,
                                uint32_t imm12) {
    if (rd > 30u || rn > 30u || imm12 > 0xFFFu) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x91400000u | (imm12 << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_add_x_lsl(A64Emitter *emitter,
                        unsigned rd,
                        unsigned rn,
                        unsigned rm,
                        unsigned shift) {
    if (rd > 30u || rn > 30u || rm > 30u || shift > 63u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x8B000000u | (rm << 16u) | (shift << 10u) | (rn << 5u) | rd);
}

void a64_emit_cmp_w_imm(A64Emitter *emitter, unsigned rn, uint32_t imm12) {
    a64_emit_subs_w_imm(emitter, A64_WZR, rn, imm12);
}

void a64_emit_cmp_w_lsr(A64Emitter *emitter,
                        unsigned rn,
                        unsigned rm,
                        unsigned shift) {
    if (rn > 30u || rm > 30u || shift > 31u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x6B40001Fu | (rm << 16u) | (shift << 10u) | (rn << 5u));
}

void a64_emit_adds_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x2B000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_subs_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x6B000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_mrs_nzcv(A64Emitter *emitter, unsigned rt) {
    if (rt > 30u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter, 0xD53B4200u | (uint32_t)rt);
}

void a64_emit_ubfx_w(A64Emitter *emitter,
                     unsigned rd,
                     unsigned rn,
                     unsigned lsb,
                     unsigned width) {
    if (rd > 30u || rn > 30u || width == 0u || lsb + width > 32u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x53000000u | (lsb << 16u) | ((lsb + width - 1u) << 10u) |
             (rn << 5u) | rd);
}

void a64_emit_sxtb_w(A64Emitter *emitter, unsigned rd, unsigned rn) {
    a64_emit(emitter, 0x13001C00u | (rn << 5u) | rd);
}

void a64_emit_sxth_w(A64Emitter *emitter, unsigned rd, unsigned rn) {
    a64_emit(emitter, 0x13003C00u | (rn << 5u) | rd);
}

void a64_emit_lsr_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift) {
    if (rd > 30u || rn > 30u || shift > 31u) {
        emitter->failed = 1;
        return;
    }
    if (shift == 0u) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    a64_emit(emitter,
             0x53000000u | ((uint32_t)shift << 16u) | (31u << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_lsl_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift) {
    if (rd > 30u || rn > 30u || shift > 31u) {
        emitter->failed = 1;
        return;
    }
    if (shift == 0u) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    const unsigned immr = (32u - shift) & 31u;
    const unsigned imms = 31u - shift;
    a64_emit(emitter,
             0x53000000u | ((uint32_t)immr << 16u) |
             ((uint32_t)imms << 10u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_ror_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift) {
    if (rd > 30u || rn > 30u || shift > 31u) {
        emitter->failed = 1;
        return;
    }
    if (shift == 0u) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    /* EXTR Wd, Wn, Wn, #shift */
    a64_emit(emitter,
             0x13800000u | (rn << 16u) | (shift << 10u) | (rn << 5u) | rd);
}

void a64_emit_bfi_w(A64Emitter *emitter,
                    unsigned rd,
                    unsigned rn,
                    unsigned lsb,
                    unsigned width) {
    a64_emit(emitter,
             0x33000000u | (((32u - lsb) & 31u) << 16u) |
             ((width - 1u) << 10u) | (rn << 5u) | rd);
}

void a64_emit_and_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x0A000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_orr_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x2A000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_eor_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x4A000000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_eor_w_lsr(A64Emitter *emitter,
                        unsigned rd,
                        unsigned rn,
                        unsigned rm,
                        unsigned shift) {
    a64_emit(emitter,
             0x4A400000u | (rm << 16u) | (shift << 10u) | (rn << 5u) | rd);
}

void a64_emit_mvn_w(A64Emitter *emitter, unsigned rd, unsigned rm) {
    a64_emit(emitter,
             0x2A2003E0u | ((uint32_t)rm << 16u) | (uint32_t)rd);
}

int a64_encode_bitmask32(uint32_t imm, unsigned *immr_out, unsigned *imms_out) {
    if (imm == 0u || imm == 0xFFFFFFFFu) {
        return 0;
    }
    /* Non-wrapping single contiguous run of 1s */
    const unsigned lsb = (unsigned)__builtin_ctz(imm);
    const uint32_t shifted = imm >> lsb;
    if ((shifted & (shifted + 1u)) == 0u) {
        const unsigned width = (unsigned)__builtin_popcount(shifted);
        *immr_out = (32u - lsb) & 31u;
        *imms_out = width - 1u;
        return 1;
    }
    /* Wrapping single contiguous run of 1s (complement is non-wrapping) */
    const uint32_t inv = ~imm;
    const unsigned z_lsb = (unsigned)__builtin_ctz(inv);
    const uint32_t z_shifted = inv >> z_lsb;
    if ((z_shifted & (z_shifted + 1u)) == 0u) {
        const unsigned z_width = (unsigned)__builtin_popcount(z_shifted);
        const unsigned width = 32u - z_width;
        const unsigned run_lsb = (z_lsb + z_width) & 31u;
        *immr_out = (32u - run_lsb) & 31u;
        *imms_out = width - 1u;
        return 1;
    }
    return 0;
}

void a64_emit_and_w_imm(A64Emitter *emitter,
                        unsigned rd,
                        unsigned rn,
                        uint32_t value) {
    unsigned immr = 0u, imms = 0u;
    if (value == 0u) {
        a64_emit_mov_w_imm(emitter, rd, 0u);
        return;
    }
    if (value == 0xFFFFFFFFu) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    if (a64_encode_bitmask32(value, &immr, &imms)) {
        a64_emit(emitter,
                 0x12000000u | (immr << 16u) | (imms << 10u) |
                 (rn << 5u) | rd);
        return;
    }
    a64_emit_mov_w_imm(emitter, A64_X9, value);
    a64_emit_and_w(emitter, rd, rn, A64_X9);
}

void a64_emit_orr_w_imm(A64Emitter *emitter,
                        unsigned rd,
                        unsigned rn,
                        uint32_t value) {
    unsigned immr = 0u, imms = 0u;
    if (value == 0u) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    if (value == 0xFFFFFFFFu) {
        a64_emit_mov_w_imm(emitter, rd, 0xFFFFFFFFu);
        return;
    }
    if (a64_encode_bitmask32(value, &immr, &imms)) {
        a64_emit(emitter,
                 0x32000000u | (immr << 16u) | (imms << 10u) |
                 (rn << 5u) | rd);
        return;
    }
    a64_emit_mov_w_imm(emitter, A64_X9, value);
    a64_emit_orr_w(emitter, rd, rn, A64_X9);
}

void a64_emit_eor_w_imm(A64Emitter *emitter,
                        unsigned rd,
                        unsigned rn,
                        uint32_t value) {
    unsigned immr = 0u, imms = 0u;
    if (value == 0u) {
        a64_emit_mov_w(emitter, rd, rn);
        return;
    }
    if (value == 0xFFFFFFFFu) {
        a64_emit_mvn_w(emitter, rd, rn);
        return;
    }
    if (a64_encode_bitmask32(value, &immr, &imms)) {
        a64_emit(emitter,
                 0x52000000u | (immr << 16u) | (imms << 10u) |
                 (rn << 5u) | rd);
        return;
    }
    a64_emit_mov_w_imm(emitter, A64_X9, value);
    a64_emit_eor_w(emitter, rd, rn, A64_X9);
}

void a64_emit_tst_w_imm(A64Emitter *emitter, unsigned rn, uint32_t mask) {
    unsigned immr = 0u, imms = 0u;
    if (!a64_encode_bitmask32(mask, &immr, &imms)) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter,
             0x7200001Fu | (immr << 16u) | (imms << 10u) | (rn << 5u));
}

void a64_emit_lslv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1AC02000u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_lsrv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1AC02400u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_asrv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1AC02800u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_rorv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1AC02C00u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_neg_w(A64Emitter *emitter, unsigned rd, unsigned rm) {
    a64_emit(emitter,
             0x4B0003E0u | ((uint32_t)rm << 16u) | (uint32_t)rd);
}

void a64_emit_mul_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1B007C00u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_udiv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm) {
    a64_emit(emitter,
             0x1AC00800u | ((uint32_t)rm << 16u) |
             ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_msub_w(A64Emitter *emitter,
                     unsigned rd,
                     unsigned rn,
                     unsigned rm,
                     unsigned ra) {
    a64_emit(emitter,
             0x1B008000u | ((uint32_t)rm << 16u) |
             ((uint32_t)ra << 10u) | ((uint32_t)rn << 5u) | (uint32_t)rd);
}

void a64_emit_cset_w(A64Emitter *emitter, unsigned rd, unsigned condition) {
    a64_emit(emitter,
             0x1A9F07E0u | (((condition ^ 1u) & 0xFu) << 12u) | (uint32_t)rd);
}

void a64_emit_blr(A64Emitter *emitter, unsigned rn) {
    if (rn > 30u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter, 0xD63F0000u | ((uint32_t)rn << 5u));
}

void a64_emit_br(A64Emitter *emitter, unsigned rn) {
    if (rn > 30u) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter, 0xD61F0000u | ((uint32_t)rn << 5u));
}

void a64_emit_function_address(A64Emitter *emitter,
                               unsigned rd,
                               const void *representation,
                               size_t representation_size) {
    uint64_t address = 0u;
    if (!representation || representation_size > sizeof(address)) {
        emitter->failed = 1;
        return;
    }
    memcpy(&address, representation, representation_size);
    a64_emit_mov_x_imm(emitter, rd, address);
}

void a64_emit_prepare_call(A64Emitter *emitter) {
    a64_emit_mov_x(emitter, A64_X0, A64_X19);
    a64_emit_mov_x(emitter, A64_X1, A64_X20);
}

/* Update ZF/SF and clear CF/OF without reading NZCV (avoids MRS stall). */
void a64_emit_logic_flags(A64Emitter *emitter, unsigned result_reg) {
    if (emitter->omit_flags) {
        return;
    }
    a64_emit_cmp_w_imm(emitter, result_reg, 0u);
    a64_emit_cset_w(emitter, A64_X11, A64_COND_EQ);
    a64_emit_ldr_w(emitter, A64_X12, A64_X20, offsetof(VCPU, flags));
    a64_emit_bfi_w(emitter, A64_X12, A64_X11, 3u, 1u);
    a64_emit_lsr_w(emitter, A64_X11, result_reg, 31u);
    a64_emit_bfi_w(emitter, A64_X12, A64_X11, 4u, 1u);
    a64_emit_bfi_w(emitter, A64_X12, A64_WZR, 0u, 1u);
    a64_emit_bfi_w(emitter, A64_X12, A64_WZR, 5u, 1u);
    a64_emit_str_w(emitter, A64_X12, A64_X20, offsetof(VCPU, flags));
}

/*
 * After ADDS/SUBS, NZCV contains N:31 Z:30 C:29 V:28. Guest subtraction CF
 * denotes borrow, so it is the inverse of AArch64 C.
 */
void a64_emit_arithmetic_flags(A64Emitter *emitter, int subtract) {
    if (emitter->omit_flags) {
        return;
    }
    a64_emit_mrs_nzcv(emitter, A64_X11);
    a64_emit_ldr_w(emitter, A64_X12, A64_X20, offsetof(VCPU, flags));
    a64_emit_lsr_w(emitter, A64_X14, A64_X11, 30u);
    a64_emit_bfi_w(emitter, A64_X12, A64_X14, 3u, 2u);
    a64_emit_lsr_w(emitter, A64_X14, A64_X11, 29u);
    if (subtract) {
        a64_emit_eor_w_imm(emitter, A64_X14, A64_X14, 1u);
    }
    a64_emit_bfi_w(emitter, A64_X12, A64_X14, 0u, 1u);
    a64_emit_lsr_w(emitter, A64_X14, A64_X11, 28u);
    a64_emit_bfi_w(emitter, A64_X12, A64_X14, 5u, 1u);
    a64_emit_str_w(emitter, A64_X12, A64_X20, offsetof(VCPU, flags));
}

size_t a64_reg_offset(unsigned guest_reg) {
    return offsetof(VCPU, regs) + (size_t)guest_reg * sizeof(uint32_t);
}

int a64_guest_reg_valid(unsigned guest_reg) {
    return guest_reg < REG_COUNT;
}

unsigned a64_cached_host_reg(const A64Emitter *emitter, unsigned guest_reg) {
    if (guest_reg < REG_COUNT) {
        const int8_t slot = emitter->reg_cache.guest_to_slot[guest_reg];
        if (slot >= 0) {
            return A64_X23 + (unsigned)slot;
        }
    }
    return 0xFFu;
}

unsigned a64_read_guest_reg(A64Emitter *emitter,
                            unsigned guest_reg,
                            unsigned scratch_reg) {
    const unsigned cached = a64_cached_host_reg(emitter, guest_reg);
    if (cached != 0xFFu) {
        return cached;
    }
    a64_emit_ldr_w(emitter, scratch_reg, A64_X20, a64_reg_offset(guest_reg));
    return scratch_reg;
}

unsigned a64_dest_host_reg(const A64Emitter *emitter,
                           unsigned guest_reg,
                           unsigned scratch_reg) {
    const unsigned cached = a64_cached_host_reg(emitter, guest_reg);
    return cached != 0xFFu ? cached : scratch_reg;
}

void a64_commit_guest_reg(A64Emitter *emitter,
                          unsigned guest_reg,
                          unsigned src_reg) {
    const unsigned cached = a64_cached_host_reg(emitter, guest_reg);
    if (cached != 0xFFu) {
        if (cached != src_reg) {
            a64_emit_mov_w(emitter, cached, src_reg);
        }
        return;
    }
    a64_emit_str_w(emitter, src_reg, A64_X20, a64_reg_offset(guest_reg));
}

void a64_emit_load_cached_regs(A64Emitter *emitter) {
    for (uint32_t s = 0u; s < emitter->reg_cache.count; s++) {
        const unsigned g = emitter->reg_cache.slot_guest[s];
        a64_emit_ldr_w(emitter, A64_X23 + s, A64_X20, a64_reg_offset(g));
    }
}

void a64_emit_flush_dirty_regs(A64Emitter *emitter) {
    for (uint32_t s = 0u; s < emitter->reg_cache.count; s++) {
        if (emitter->reg_cache.slot_written[s]) {
            const unsigned g = emitter->reg_cache.slot_guest[s];
            a64_emit_str_w(emitter, A64_X23 + s, A64_X20, a64_reg_offset(g));
        }
    }
}

void a64_emit_flush_pending_ops(A64Emitter *emitter) {
    if (emitter->pending_ops != 0u) {
        a64_emit_add_w_imm(emitter, A64_X21, A64_X21, emitter->pending_ops);
        emitter->pending_ops = 0u;
    }
}

void a64_emit_guest_position_raw(A64Emitter *emitter,
                                 vm_addr_t op_ip,
                                 vm_addr_t next_ip) {
    a64_emit_mov_x_imm(emitter, A64_X8, (uint64_t)op_ip);
    a64_emit_str_x(emitter, A64_X8, A64_X20, offsetof(VCPU, last_ip));
    a64_emit_mov_x_imm(emitter, A64_X8, (uint64_t)next_ip);
    a64_emit_str_x(emitter, A64_X8, A64_X20, offsetof(VCPU, ip));
}

void a64_emit_guest_position(A64Emitter *emitter, const VM_DecodedOp *op) {
    a64_emit_guest_position_raw(emitter,
                                op->ip,
                                op->ip + (vm_addr_t)sizeof(uint64_t));
}

void a64_emit_store_ip(A64Emitter *emitter, vm_addr_t target) {
    a64_emit_mov_x_imm(emitter, A64_X8, (uint64_t)target);
    a64_emit_str_x(emitter, A64_X8, A64_X20, offsetof(VCPU, ip));
}

/*
 * Flush dirty cached registers, then either chain directly to target_reg
 * via ctx->dispatch or store last_ip/ip and exit to C.
 * Expects w_target in target_reg (must NOT be X10, X11, X12, X16).
 */
void a64_emit_chain_reg(A64Emitter *emitter,
                        unsigned target_reg,
                        vm_addr_t last_ip) {
    /* Copy target into W8 before flushing if needed, so X8 holds zero-ext target */
    a64_emit_mov_w(emitter, A64_X8, target_reg);
    a64_emit_flush_dirty_regs(emitter);

    /* Budget check */
    a64_emit_cmp_w_imm(emitter, A64_X21, VM_JIT_NATIVE_LOOP_BUDGET);
    const size_t budget_miss = emitter->count;
    a64_emit(emitter, 0u);

    /* Dispatch table lookup:
     * idx = (target_ip >> 3) & 2047
     * slot = ctx + 4096 + idx * 16 + 16 */
    a64_emit_ubfx_w(emitter, A64_X10, A64_X8, 3u, VM_JIT_DISPATCH_BITS);
    a64_emit_add_x_imm12_lsl12(emitter, A64_X11, A64_X22, 1u);
    a64_emit_add_x_lsl(emitter, A64_X11, A64_X11, A64_X10, 4u);
    a64_emit_ldr_w(emitter, A64_X12, A64_X11, 16u); /* slot.start_ip */
    a64_emit_subs_w(emitter, A64_WZR, A64_X12, A64_X8);
    const size_t tag_miss = emitter->count;
    a64_emit(emitter, 0u);
    a64_emit_ldr_x(emitter, A64_X16, A64_X11, 24u); /* slot.chain_entry */
    a64_emit_br(emitter, A64_X16);

    /* Miss / budget exit path */
    const size_t miss_word = emitter->count;
    a64_patch_cond_branch_to(emitter, budget_miss, miss_word, A64_COND_CS);
    a64_patch_cond_branch_to(emitter, tag_miss, miss_word, A64_COND_NE);
    a64_emit_mov_x_imm(emitter, A64_X9, (uint64_t)last_ip);
    a64_emit_str_x(emitter, A64_X9, A64_X20, offsetof(VCPU, last_ip));
    a64_emit_str_x(emitter, A64_X8, A64_X20, offsetof(VCPU, ip));
    const size_t exit_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                  exit_br, 0u, 0u, 0u, 0u);
}

void a64_emit_chain_const(A64Emitter *emitter,
                          vm_addr_t target_ip,
                          vm_addr_t last_ip) {
    a64_emit_mov_w_imm(emitter, A64_X8, target_ip);
    a64_emit_chain_reg(emitter, A64_X8, last_ip);
}

uint32_t a64_add_stub(A64Emitter *emitter, const A64ColdStub *stub) {
    if (!emitter || !stub || emitter->failed) {
        return 0u;
    }
    if (emitter->stub_count >= A64_MAX_STUBS) {
        emitter->failed = 1;
        return 0u;
    }
    const uint32_t idx = (uint32_t)emitter->stub_count++;
    emitter->stubs[idx] = *stub;
    return idx;
}

#endif /* __aarch64__ */
