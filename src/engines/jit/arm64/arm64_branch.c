#include "arm64_internal.h"

#if defined(__aarch64__)

void a64_patch_test_branch(A64Emitter *emitter,
                           size_t branch_index,
                           unsigned rt,
                           unsigned bit,
                           int branch_if_nonzero) {
    size_t distance;
    uint32_t word;
    if (!emitter || branch_index >= emitter->count || rt > 31u || bit > 31u) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }
    distance = emitter->count - branch_index;
    if (distance > 0x1FFFu) {
        emitter->failed = 1;
        return;
    }
    word = branch_if_nonzero ? 0x37000000u : 0x36000000u;
    word |= ((uint32_t)bit & 0x1Fu) << 19u;
    word |= ((uint32_t)distance & 0x3FFFu) << 5u;
    word |= (uint32_t)rt;
    emitter->words[branch_index] = word;
}

static void a64_patch_test_branch_to(A64Emitter *emitter,
                                     size_t branch_index,
                                     size_t target_word,
                                     unsigned rt,
                                     unsigned bit,
                                     int branch_if_nonzero) {
    const int64_t distance = (int64_t)target_word - (int64_t)branch_index;
    uint32_t word;
    if (!emitter || branch_index >= emitter->count || rt > 31u || bit > 31u) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }
    if (distance < -(1ll << 13) || distance >= (1ll << 13)) {
        emitter->failed = 1;
        return;
    }
    word = branch_if_nonzero ? 0x37000000u : 0x36000000u;
    word |= ((uint32_t)bit & 0x1Fu) << 19u;
    word |= ((uint32_t)distance & 0x3FFFu) << 5u;
    word |= (uint32_t)rt;
    emitter->words[branch_index] = word;
}

void a64_patch_cbz_to(A64Emitter *emitter,
                      size_t branch_index,
                      size_t target_word,
                      unsigned rt,
                      int branch_if_nonzero,
                      int is_64bit) {
    const int64_t distance = (int64_t)target_word - (int64_t)branch_index;
    uint32_t base;
    if (!emitter || branch_index >= emitter->count || rt > 31u) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }
    if (distance < -(1ll << 18) || distance >= (1ll << 18)) {
        emitter->failed = 1;
        return;
    }
    if (is_64bit) {
        base = branch_if_nonzero ? 0xB5000000u : 0xB4000000u;
    } else {
        base = branch_if_nonzero ? 0x35000000u : 0x34000000u;
    }
    emitter->words[branch_index] =
        base | (((uint32_t)distance & 0x7FFFFu) << 5u) | (uint32_t)rt;
}

void a64_patch_cond_branch_to(A64Emitter *emitter,
                              size_t branch_index,
                              size_t target_word,
                              unsigned condition) {
    const int64_t distance = (int64_t)target_word - (int64_t)branch_index;
    if (!emitter || branch_index >= emitter->count || condition > 15u) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }
    if (distance < -(1ll << 18) || distance >= (1ll << 18)) {
        emitter->failed = 1;
        return;
    }
    emitter->words[branch_index] =
        0x54000000u |
        (((uint32_t)distance & 0x7FFFFu) << 5u) |
        (uint32_t)condition;
}

void a64_patch_b_to(A64Emitter *emitter,
                    size_t branch_index,
                    size_t target_word) {
    const int64_t distance = (int64_t)target_word - (int64_t)branch_index;
    if (!emitter || branch_index >= emitter->count) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }
    if (distance < -(1ll << 25) || distance >= (1ll << 25)) {
        emitter->failed = 1;
        return;
    }
    emitter->words[branch_index] =
        0x14000000u | ((uint32_t)distance & 0x03FFFFFFu);
}

void a64_apply_fixups(A64Emitter *emitter,
                      const size_t *op_words,
                      uint32_t op_count,
                      size_t exit_word,
                      size_t standalone_epilogue_word) {
    if (!emitter || !op_words) {
        if (emitter) {
            emitter->failed = 1;
        }
        return;
    }

    for (size_t i = 0u; i < emitter->fixup_count && !emitter->failed; ++i) {
        const A64BranchFixup *fixup = &emitter->fixups[i];
        size_t target_word;

        switch (fixup->target_kind) {
            case A64_FIXUP_TARGET_OP:
                if (fixup->target_index >= op_count) {
                    emitter->failed = 1;
                    return;
                }
                target_word = op_words[fixup->target_index];
                break;

            case A64_FIXUP_TARGET_EXIT:
                target_word = exit_word;
                break;

            case A64_FIXUP_TARGET_STANDALONE_EPILOGUE:
                target_word = standalone_epilogue_word;
                break;

            case A64_FIXUP_TARGET_STUB:
                if (fixup->target_index >= emitter->stub_count) {
                    emitter->failed = 1;
                    return;
                }
                target_word = emitter->stub_words[fixup->target_index];
                break;

            default:
                emitter->failed = 1;
                return;
        }

        switch (fixup->kind) {
            case A64_FIXUP_B:
                a64_patch_b_to(emitter, fixup->word_index, target_word);
                break;
            case A64_FIXUP_TBZ:
                a64_patch_test_branch_to(emitter, fixup->word_index,
                                         target_word, fixup->rt,
                                         fixup->bit, 0);
                break;
            case A64_FIXUP_TBNZ:
                a64_patch_test_branch_to(emitter, fixup->word_index,
                                         target_word, fixup->rt,
                                         fixup->bit, 1);
                break;
            case A64_FIXUP_CBZ:
                a64_patch_cbz_to(emitter, fixup->word_index,
                                 target_word, fixup->rt, 0,
                                 fixup->bit != 0u);
                break;
            case A64_FIXUP_CBNZ:
                a64_patch_cbz_to(emitter, fixup->word_index,
                                 target_word, fixup->rt, 1,
                                 fixup->bit != 0u);
                break;
            case A64_FIXUP_BCOND:
                a64_patch_cond_branch_to(emitter, fixup->word_index,
                                         target_word, fixup->condition);
                break;
            default:
                emitter->failed = 1;
                return;
        }
    }
}

void a64_emit_b_to(A64Emitter *emitter, size_t target_index) {
    const int64_t distance =
        (int64_t)target_index - (int64_t)emitter->count;
    if (distance < -(1ll << 25) || distance >= (1ll << 25)) {
        emitter->failed = 1;
        return;
    }
    a64_emit(emitter, 0x14000000u | ((uint32_t)distance & 0x03FFFFFFu));
}

int a64_is_conditional_branch(uint8_t op) {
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

int a64_is_branch(uint8_t op) {
    return op == OP_JMP || op == OP_RJMP || a64_is_conditional_branch(op);
}

void a64_add_fixup(A64Emitter *emitter,
                   A64FixupKind kind,
                   A64FixupTargetKind target_kind,
                   size_t word_index,
                   uint32_t target_index,
                   unsigned rt,
                   unsigned bit,
                   unsigned condition) {
    if (!emitter || emitter->failed) {
        return;
    }
    if (emitter->fixup_count >= A64_MAX_FIXUPS) {
        emitter->failed = 1;
        return;
    }
    A64BranchFixup *fixup = &emitter->fixups[emitter->fixup_count++];
    fixup->kind = kind;
    fixup->target_kind = target_kind;
    fixup->word_index = word_index;
    fixup->target_index = target_index;
    fixup->rt = rt;
    fixup->bit = bit;
    fixup->condition = condition;
}

vm_addr_t a64_relative_target(const VM_DecodedOp *op) {
    const int64_t target = (int64_t)op->ip + (int64_t)op->imm;
    return (vm_addr_t)target;
}

int a64_direct_branch_target(const VM_DecodedOp *op, vm_addr_t *target) {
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
            *target = a64_relative_target(op);
            return 1;
        default:
            return 0;
    }
}

int a64_find_block_target(const VmJitBlock *block,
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

unsigned a64_fused_cond_code(uint8_t branch_op, int subtract) {
    switch (branch_op) {
        case OP_JZ:
        case OP_RJZ:
            return A64_COND_EQ;
        case OP_JNZ:
        case OP_RJNZ:
            return A64_COND_NE;
        case OP_JC:
        case OP_RJC:
            /* Guest borrow CF is !AArch64_C for SUB/CMP, and AArch64_C for ADD. */
            return subtract ? A64_COND_CC : A64_COND_CS;
        case OP_JNC:
        case OP_RJNC:
            return subtract ? A64_COND_CS : A64_COND_CC;
        case OP_JG:
        case OP_RJG:
            return A64_COND_GT;
        case OP_JGE:
        case OP_RJGE:
            return A64_COND_GE;
        case OP_JL:
        case OP_RJL:
            return A64_COND_LT;
        case OP_JLE:
        case OP_RJLE:
            return A64_COND_LE;
        default:
            return 0xFFu;
    }
}

/*
 * Emit a branch testing VCPU::flags (FLAG_CF=bit0, FLAG_ZF=bit3,
 * FLAG_SF=bit4, FLAG_OF=bit5).
 */
void a64_emit_flags_branch(A64Emitter *emitter,
                           uint8_t branch_op,
                           int invert,
                           A64FixupTargetKind target_kind,
                           uint32_t target_index) {
    a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, flags));
    size_t br_word;

    switch (branch_op) {
        case OP_JZ:
        case OP_RJZ:
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBZ : A64_FIXUP_TBNZ,
                          target_kind, br_word, target_index,
                          A64_X8, 3u, 0u);
            return;

        case OP_JNZ:
        case OP_RJNZ:
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBNZ : A64_FIXUP_TBZ,
                          target_kind, br_word, target_index,
                          A64_X8, 3u, 0u);
            return;

        case OP_JC:
        case OP_RJC:
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBZ : A64_FIXUP_TBNZ,
                          target_kind, br_word, target_index,
                          A64_X8, 0u, 0u);
            return;

        case OP_JNC:
        case OP_RJNC:
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBNZ : A64_FIXUP_TBZ,
                          target_kind, br_word, target_index,
                          A64_X8, 0u, 0u);
            return;

        case OP_JGE:
        case OP_RJGE:
            /* SF == OF -> bit 4 of (flags ^ (flags >> 1)) is 0 */
            a64_emit_eor_w_lsr(emitter, A64_X9, A64_X8, A64_X8, 1u);
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBNZ : A64_FIXUP_TBZ,
                          target_kind, br_word, target_index,
                          A64_X9, 4u, 0u);
            return;

        case OP_JL:
        case OP_RJL:
            /* SF != OF -> bit 4 of (flags ^ (flags >> 1)) is 1 */
            a64_emit_eor_w_lsr(emitter, A64_X9, A64_X8, A64_X8, 1u);
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_TBZ : A64_FIXUP_TBNZ,
                          target_kind, br_word, target_index,
                          A64_X9, 4u, 0u);
            return;

        case OP_JG:
        case OP_RJG:
            /* ZF == 0 && SF == OF -> ((flags & 0x08) | ((flags ^ (flags >> 1)) & 0x10)) == 0 */
            a64_emit_eor_w_lsr(emitter, A64_X9, A64_X8, A64_X8, 1u);
            a64_emit_and_w_imm(emitter, A64_X9, A64_X9, FLAG_SF);
            a64_emit_and_w_imm(emitter, A64_X8, A64_X8, FLAG_ZF);
            a64_emit_orr_w(emitter, A64_X9, A64_X9, A64_X8);
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_CBNZ : A64_FIXUP_CBZ,
                          target_kind, br_word, target_index,
                          A64_X9, 0u, 0u);
            return;

        case OP_JLE:
        case OP_RJLE:
            /* ZF == 1 || SF != OF -> ((flags & 0x08) | ((flags ^ (flags >> 1)) & 0x10)) != 0 */
            a64_emit_eor_w_lsr(emitter, A64_X9, A64_X8, A64_X8, 1u);
            a64_emit_and_w_imm(emitter, A64_X9, A64_X9, FLAG_SF);
            a64_emit_and_w_imm(emitter, A64_X8, A64_X8, FLAG_ZF);
            a64_emit_orr_w(emitter, A64_X9, A64_X9, A64_X8);
            br_word = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter,
                          invert ? A64_FIXUP_CBZ : A64_FIXUP_CBNZ,
                          target_kind, br_word, target_index,
                          A64_X9, 0u, 0u);
            return;

        default:
            emitter->failed = 1;
            return;
    }
}

#endif /* __aarch64__ */
