#include "arm64_internal.h"

#if defined(__aarch64__)

static int vm_jit_arm64_available(void) {
    return sizeof(void *) == 8u && sizeof(size_t) == 8u;
}

static int vm_jit_arm64_supports_opcode(uint8_t op) {
    switch (op) {
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_MOD:
        case OP_MOV:
        case OP_MOVI:
        case OP_INC:
        case OP_ADDI:
        case OP_SUBI:
        case OP_CMP:
        case OP_CMPI:
        case OP_AND:
        case OP_OR:
        case OP_XOR:
        case OP_NOT:
        case OP_ANDI:
        case OP_ORI:
        case OP_XORI:
        case OP_SHL:
        case OP_SHR:
        case OP_SAR:
        case OP_SHLI:
        case OP_SHRI:
        case OP_ROL:
        case OP_ROR:
        case OP_ROLI:
        case OP_RORI:
        case OP_LOAD:
        case OP_LOAD16:
        case OP_LOAD32:
        case OP_LOADS8:
        case OP_LOADS16:
        case OP_LOADX:
        case OP_LOADX16:
        case OP_LOADX32:
        case OP_STORE:
        case OP_STORE16:
        case OP_STORE32:
        case OP_STOREX:
        case OP_STOREX16:
        case OP_STOREX32:
        case OP_PUSH:
        case OP_POP:
        case OP_CALL:
        case OP_RCALL:
        case OP_CALLR:
        case OP_RET:
        case OP_JMP:
        case OP_RJMP:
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
        case OP_FENCE:
        case OP_PAUSE:
        case OP_CPUID:
            return 1;
        default:
            return 0;
    }
}

static int vm_jit_arm64_terminates_block(uint8_t op) {
    switch (op) {
        case OP_JMP:
        case OP_RJMP:
        case OP_CALL:
        case OP_RCALL:
        case OP_CALLR:
        case OP_RET:
            return 1;
        default:
            return 0;
    }
}

static int a64_op_unconditionally_overwrites_flags(uint8_t op,
                                                   int use_inline_fast_mem) {
    switch (op) {
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_MOV:
        case OP_MOVI:
        case OP_INC:
        case OP_ADDI:
        case OP_SUBI:
        case OP_CMP:
        case OP_CMPI:
        case OP_AND:
        case OP_OR:
        case OP_XOR:
        case OP_NOT:
        case OP_ANDI:
        case OP_ORI:
        case OP_XORI:
        case OP_SHL:
        case OP_SHR:
        case OP_SAR:
        case OP_SHLI:
        case OP_SHRI:
        case OP_ROL:
        case OP_ROR:
        case OP_ROLI:
        case OP_RORI:
        case OP_CPUID:
            return 1;
        case OP_LOAD:
        case OP_LOAD16:
        case OP_LOAD32:
        case OP_LOADS8:
        case OP_LOADS16:
        case OP_LOADX:
        case OP_LOADX16:
        case OP_LOADX32:
            return use_inline_fast_mem;
        default:
            return 0;
    }
}

static int a64_op_reads_flags(uint8_t op, int use_inline_fast_mem) {
    if (a64_is_conditional_branch(op)) {
        return 1;
    }
    /* When custom memory hooks are installed (e.g. flag-materialization tests),
     * treat memory ops as potentially inspecting cpu->flags. */
    if (!use_inline_fast_mem) {
        switch (op) {
            case OP_LOAD:
            case OP_LOAD16:
            case OP_LOAD32:
            case OP_LOADS8:
            case OP_LOADS16:
            case OP_LOADX:
            case OP_LOADX16:
            case OP_LOADX32:
            case OP_STORE:
            case OP_STORE16:
            case OP_STORE32:
            case OP_STOREX:
            case OP_STOREX16:
            case OP_STOREX32:
                return 1;
            default:
                break;
        }
    }
    return 0;
}

static void a64_analyze_block(const VmJitBlock *block,
                              int use_inline_fast_mem,
                              uint8_t *is_target,
                              uint8_t *flags_live_in,
                              uint8_t *flags_live_out,
                              A64RegCache *reg_cache) {
    uint32_t reg_weight[REG_COUNT];
    uint8_t reg_written[REG_COUNT];
    uint8_t in_loop[VM_JIT_BLOCK_MAX_OPS];

    memset(is_target, 0, block->count);
    memset(flags_live_in, 1, block->count);
    memset(flags_live_out, 1, block->count);
    memset(reg_weight, 0, sizeof(reg_weight));
    memset(reg_written, 0, sizeof(reg_written));
    memset(in_loop, 0, block->count);
    memset(reg_cache, 0, sizeof(*reg_cache));
    for (uint32_t r = 0u; r < REG_COUNT; r++) {
        reg_cache->guest_to_slot[r] = -1;
    }

    /* 1. Identify intra-block branch targets and loop bodies. */
    for (uint32_t i = 0u; i < block->count; i++) {
        vm_addr_t target_ip = 0u;
        uint32_t target_idx = 0u;
        if (a64_is_branch(block->ops[i].op) &&
            a64_direct_branch_target(&block->ops[i], &target_ip) &&
            a64_find_block_target(block, target_ip, &target_idx)) {
            is_target[target_idx] = 1u;
            if (target_idx <= i) {
                for (uint32_t k = target_idx; k <= i; k++) {
                    in_loop[k] = 1u;
                }
            }
        }
    }

    /* 2. Backwards flag-liveness fixed-point iteration. */
    for (uint32_t iter = 0u; iter < 4u; iter++) {
        int changed = 0;
        for (int idx = (int)block->count - 1; idx >= 0; idx--) {
            const uint32_t i = (uint32_t)idx;
            const VM_DecodedOp *op = &block->ops[i];
            uint8_t out_live = 0u;

            if (op->op == OP_JMP || op->op == OP_RJMP) {
                vm_addr_t target_ip = 0u;
                uint32_t target_idx = 0u;
                if (a64_direct_branch_target(op, &target_ip) &&
                    a64_find_block_target(block, target_ip, &target_idx)) {
                    out_live |= flags_live_in[target_idx];
                } else {
                    out_live = 1u;
                }
            } else if (op->op == OP_CALL || op->op == OP_RCALL ||
                       op->op == OP_CALLR || op->op == OP_RET) {
                out_live = 1u;
            } else {
                if (i + 1u < block->count) {
                    out_live |= flags_live_in[i + 1u];
                } else {
                    out_live = 1u;
                }
                if (a64_is_conditional_branch(op->op)) {
                    vm_addr_t target_ip = 0u;
                    uint32_t target_idx = 0u;
                    if (a64_direct_branch_target(op, &target_ip) &&
                        a64_find_block_target(block, target_ip, &target_idx)) {
                        out_live |= flags_live_in[target_idx];
                    } else {
                        out_live = 1u;
                    }
                }
            }

            uint8_t in_live = out_live;
            if (a64_op_unconditionally_overwrites_flags(op->op,
                                                        use_inline_fast_mem)) {
                in_live = 0u;
            }
            if (a64_op_reads_flags(op->op, use_inline_fast_mem)) {
                in_live = 1u;
            }
            if (flags_live_out[i] != out_live || flags_live_in[i] != in_live) {
                flags_live_out[i] = out_live;
                flags_live_in[i] = in_live;
                changed = 1;
            }
        }
        if (!changed) {
            break;
        }
    }

    /* 3. Count guest register usage weights for block-level register caching. */
    for (uint32_t i = 0u; i < block->count; i++) {
        const VM_DecodedOp *op = &block->ops[i];
        const uint32_t w = in_loop[i] ? 8u : 1u;
        switch (op->op) {
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_MOD:
            case OP_AND:
            case OP_OR:
            case OP_XOR:
            case OP_SHL:
            case OP_SHR:
            case OP_SAR:
            case OP_ROL:
            case OP_ROR:
            case OP_LOADX:
            case OP_LOADX16:
            case OP_LOADX32:
                if (op->rd < REG_COUNT) {
                    reg_weight[op->rd] += w;
                    reg_written[op->rd] = 1u;
                }
                if (op->rs1 < REG_COUNT) reg_weight[op->rs1] += w;
                if (op->rs2 < REG_COUNT) reg_weight[op->rs2] += w;
                break;
            case OP_STOREX:
            case OP_STOREX16:
            case OP_STOREX32:
                if (op->rd < REG_COUNT) reg_weight[op->rd] += w;
                if (op->rs1 < REG_COUNT) reg_weight[op->rs1] += w;
                if (op->rs2 < REG_COUNT) reg_weight[op->rs2] += w;
                break;
            case OP_MOV:
            case OP_ADDI:
            case OP_SUBI:
            case OP_ANDI:
            case OP_ORI:
            case OP_XORI:
            case OP_NOT:
            case OP_SHLI:
            case OP_SHRI:
            case OP_ROLI:
            case OP_RORI:
            case OP_LOAD:
            case OP_LOAD16:
            case OP_LOAD32:
            case OP_LOADS8:
            case OP_LOADS16:
                if (op->rd < REG_COUNT) {
                    reg_weight[op->rd] += w;
                    reg_written[op->rd] = 1u;
                }
                if (op->rs1 < REG_COUNT) reg_weight[op->rs1] += w;
                break;
            case OP_STORE:
            case OP_STORE16:
            case OP_STORE32:
            case OP_CMP:
                if (op->rd < REG_COUNT) reg_weight[op->rd] += w;
                if (op->rs1 < REG_COUNT) reg_weight[op->rs1] += w;
                break;
            case OP_MOVI:
            case OP_CPUID:
            case OP_POP:
                if (op->rd < REG_COUNT) {
                    reg_weight[op->rd] += w;
                    reg_written[op->rd] = 1u;
                }
                break;
            case OP_INC:
                if (op->rd < REG_COUNT) {
                    reg_weight[op->rd] += 2u * w;
                    reg_written[op->rd] = 1u;
                }
                break;
            case OP_CMPI:
            case OP_PUSH:
            case OP_CALLR:
                if (op->rd < REG_COUNT) reg_weight[op->rd] += w;
                break;
            default:
                break;
        }
    }

    /* Select up to A64_MAX_CACHED_REGS with weight >= 2 (worth caching). */
    for (uint32_t s = 0u; s < A64_MAX_CACHED_REGS; s++) {
        uint32_t best_w = 1u;
        uint32_t best_r = REG_COUNT;
        for (uint32_t r = 0u; r < REG_COUNT; r++) {
            if (reg_cache->guest_to_slot[r] < 0 && reg_weight[r] > best_w) {
                best_w = reg_weight[r];
                best_r = r;
            }
        }
        if (best_r >= REG_COUNT) {
            break;
        }
        reg_cache->guest_to_slot[best_r] = (int8_t)s;
        reg_cache->slot_guest[s] = (uint8_t)best_r;
        reg_cache->slot_written[s] = reg_written[best_r];
        reg_cache->count = s + 1u;
    }
}

static int vm_jit_arm64_compile_trampoline(VmJitCode *out,
                                           VmJitTrampolineFn *enter_out,
                                           void **exit_out) {
    A64Emitter emitter;
    size_t exit_word;

    if (!out || !enter_out || !exit_out) {
        return 0;
    }
    memset(&emitter, 0, sizeof(emitter));

    /*
     * enter(X0 = vm, X1 = cpu, X2 = ctx, X3 = chain_entry)
     * Saves callee-saved registers once, sets up pinned state, jumps to block.
     */
    a64_emit_stp_pre(&emitter, A64_X19, A64_X20, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X21, A64_X22, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X23, A64_X24, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X25, A64_X26, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X27, A64_X28, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X29, A64_X30, A64_SP, -16);
    a64_emit_mov_x(&emitter, A64_X19, A64_X0);
    a64_emit_mov_x(&emitter, A64_X20, A64_X1);
    a64_emit_mov_w_imm(&emitter, A64_X21, 0u);
    a64_emit_mov_x(&emitter, A64_X22, A64_X2);
    a64_emit_br(&emitter, A64_X3);

    /* Shared exit trampoline target: restores callee-saved regs and returns w21 */
    exit_word = emitter.count;
    a64_emit_mov_w(&emitter, A64_X0, A64_X21);
    a64_emit_ldp_post(&emitter, A64_X29, A64_X30, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X27, A64_X28, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X25, A64_X26, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X23, A64_X24, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X21, A64_X22, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X19, A64_X20, A64_SP, 16);
    a64_emit(&emitter, 0xD65F03C0u); /* ret */

    if (emitter.failed ||
        !vm_jit_code_publish(emitter.words, emitter.count, out)) {
        return 0;
    }

    memcpy(enter_out, &out->mapping, sizeof(*enter_out));
    *exit_out = (uint8_t *)out->mapping + exit_word * sizeof(uint32_t);
    return 1;
}

static int vm_jit_arm64_compile(const VmJitBlock *block,
                                const VmJitMemoryOps *memory,
                                VmJitCode *out) {
    A64Emitter emitter;
    size_t op_words[VM_JIT_BLOCK_MAX_OPS];
    uint8_t is_target[VM_JIT_BLOCK_MAX_OPS];
    uint8_t flags_live_in[VM_JIT_BLOCK_MAX_OPS];
    uint8_t flags_live_out[VM_JIT_BLOCK_MAX_OPS];

    if (!block ||
        block->count == 0u ||
        block->count > VM_JIT_BLOCK_MAX_OPS ||
        !memory ||
        !memory->read8 ||
        !memory->read32 ||
        !memory->write8 ||
        !memory->write32 ||
        !out) {
        return 0;
    }

    const VmJitMemoryOps *default_mem = vm_jit_arm64_memory_ops();
    const int use_inline_fast_mem =
        memory->read8 == default_mem->read8 &&
        memory->read32 == default_mem->read32 &&
        memory->write8 == default_mem->write8 &&
        memory->write32 == default_mem->write32;

    memset(&emitter, 0, sizeof(emitter));
    emitter.memory = memory;
    emitter.code_page_pa = block->host_pa & ~VM_RAM_PAGE_MASK;
    emitter.use_inline_fast_mem = use_inline_fast_mem;

    a64_analyze_block(block, use_inline_fast_mem,
                      is_target, flags_live_in, flags_live_out,
                      &emitter.reg_cache);

    /*
     * Standalone C-callable entry (offset 0):
     *   Saves callee-saved regs, sets X22 = &g_empty_jit_ctx, falls through
     *   into chain_entry.
     */
    const VmJitRuntimeContext *empty_ctx = vm_jit_empty_context();
    a64_emit_stp_pre(&emitter, A64_X19, A64_X20, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X21, A64_X22, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X23, A64_X24, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X25, A64_X26, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X27, A64_X28, A64_SP, -16);
    a64_emit_stp_pre(&emitter, A64_X29, A64_X30, A64_SP, -16);
    a64_emit_mov_x(&emitter, A64_X19, A64_X0);
    a64_emit_mov_x(&emitter, A64_X20, A64_X1);
    a64_emit_mov_w_imm(&emitter, A64_X21, 0u);
    a64_emit_mov_x_imm(&emitter, A64_X22, (uint64_t)(uintptr_t)empty_ctx);

    /* Fast chained entry point (jumped to by trampoline and sibling blocks). */
    const size_t chain_entry_word = emitter.count;
    a64_emit_load_cached_regs(&emitter);

    int block_fell_through = 1;
    for (uint32_t i = 0u; i < block->count && !emitter.failed; ++i) {
        const VM_DecodedOp *op = &block->ops[i];

        if (is_target[i]) {
            a64_emit_flush_pending_ops(&emitter);
        }
        op_words[i] = emitter.count;

        /* Attempt ALU-producer + conditional-branch fusion! */
        if (i + 1u < block->count && !is_target[i + 1u] &&
            a64_try_emit_fused(&emitter, block, i, op_words, flags_live_in)) {
            op_words[i + 1u] = emitter.count;
            i++;
            continue;
        }

        if (!a64_is_branch(op->op)) {
            emitter.omit_flags = (flags_live_out[i] == 0u);
            a64_emit_one(&emitter, op);
            if (vm_jit_arm64_terminates_block(op->op)) {
                block_fell_through = 0;
            }
            continue;
        }

        /* Non-fused branch instruction */
        vm_addr_t target_ip = 0u;
        uint32_t target_index = 0u;
        if (!a64_direct_branch_target(op, &target_ip)) {
            emitter.failed = 1;
            break;
        }
        const int target_in_block =
            a64_find_block_target(block, target_ip, &target_index);

        emitter.pending_ops++;
        a64_emit_flush_pending_ops(&emitter);

        const int is_uncond = (op->op == OP_JMP || op->op == OP_RJMP);

        /* 1. Intra-block backedge */
        if (target_in_block && target_index <= i) {
            size_t skip_br = SIZE_MAX;
            if (!is_uncond) {
                /* Skip backedge if condition is FALSE */
                /* Emit inverted branch to fallthrough; patch after budget check */
                a64_emit_flags_branch(&emitter, op->op, 1,
                                      A64_FIXUP_TARGET_OP, 0u);
                /* Steal the last fixup and patch manually below */
                skip_br = emitter.fixup_count - 1u;
            }
            a64_emit_cmp_w_imm(&emitter, A64_X21, VM_JIT_NATIVE_LOOP_BUDGET);
            const size_t loop_br = emitter.count;
            a64_emit(&emitter, 0u);
            a64_patch_cond_branch_to(&emitter, loop_br,
                                     op_words[target_index], A64_COND_CC);

            A64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = A64_STUB_BACKEDGE_EXIT;
            stub.op_ip = op->ip;
            stub.target_ip = target_ip;
            const uint32_t stub_idx = a64_add_stub(&emitter, &stub);
            const size_t budget_br = emitter.count;
            a64_emit(&emitter, 0u);
            a64_add_fixup(&emitter, A64_FIXUP_B, A64_FIXUP_TARGET_STUB,
                          budget_br, stub_idx, 0u, 0u, 0u);

            if (!is_uncond && !emitter.failed) {
                /* Patch the inverted branch directly to current fallthrough */
                A64BranchFixup fx = emitter.fixups[skip_br];
                emitter.fixup_count--;
                const size_t ft = emitter.count;
                if (fx.kind == A64_FIXUP_TBZ) {
                    a64_patch_test_branch(&emitter, fx.word_index,
                                          fx.rt, fx.bit, 0);
                } else if (fx.kind == A64_FIXUP_TBNZ) {
                    a64_patch_test_branch(&emitter, fx.word_index,
                                          fx.rt, fx.bit, 1);
                } else if (fx.kind == A64_FIXUP_CBZ) {
                    a64_patch_cbz_to(&emitter, fx.word_index, ft,
                                     fx.rt, 0, 0);
                } else if (fx.kind == A64_FIXUP_CBNZ) {
                    a64_patch_cbz_to(&emitter, fx.word_index, ft,
                                     fx.rt, 1, 0);
                } else {
                    emitter.failed = 1;
                }
            } else if (is_uncond) {
                block_fell_through = 0;
            }
            continue;
        }

        /* 2. Intra-block forward branch */
        if (target_in_block) {
            if (is_uncond) {
                const size_t br_word = emitter.count;
                a64_emit(&emitter, 0u);
                a64_add_fixup(&emitter, A64_FIXUP_B, A64_FIXUP_TARGET_OP,
                              br_word, target_index, 0u, 0u, 0u);
                block_fell_through = 0;
            } else {
                a64_emit_flags_branch(&emitter, op->op, 0,
                                      A64_FIXUP_TARGET_OP, target_index);
            }
            continue;
        }

        /* 3. External branch */
        if (is_uncond) {
            a64_emit_chain_const(&emitter, target_ip, op->ip);
            block_fell_through = 0;
        } else {
            A64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = A64_STUB_COND_EXT_EXIT;
            stub.op_ip = op->ip;
            stub.target_ip = target_ip;
            const uint32_t stub_idx = a64_add_stub(&emitter, &stub);
            a64_emit_flags_branch(&emitter, op->op, 0,
                                  A64_FIXUP_TARGET_STUB, stub_idx);
        }
    }

    /* Fallthrough exit at end of block */
    if (block_fell_through && !emitter.failed) {
        const VM_DecodedOp *last_op = &block->ops[block->count - 1u];
        a64_emit_flush_pending_ops(&emitter);
        a64_emit_chain_const(&emitter,
                             last_op->ip + (vm_addr_t)sizeof(uint64_t),
                             last_op->ip);
    }

    /* Emit out-of-line cold stubs */
    a64_emit_cold_stubs(&emitter);

    /* Common exit_to_c: jump to shared trampoline exit if ctx->exit_trampoline != NULL */
    const size_t exit_word = emitter.count;
    a64_emit_ldr_x(&emitter, A64_X16, A64_X22, VM_JIT_CTX_EXIT_OFFSET);
    const size_t standalone_br = emitter.count;
    a64_emit(&emitter, 0u);
    a64_emit_br(&emitter, A64_X16);

    /* Standalone epilogue (only taken when called directly via code.entry) */
    const size_t standalone_epilogue_word = emitter.count;
    a64_patch_cbz_to(&emitter, standalone_br, standalone_epilogue_word,
                     A64_X16, 0, 1);
    a64_emit_mov_w(&emitter, A64_X0, A64_X21);
    a64_emit_ldp_post(&emitter, A64_X29, A64_X30, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X27, A64_X28, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X25, A64_X26, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X23, A64_X24, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X21, A64_X22, A64_SP, 16);
    a64_emit_ldp_post(&emitter, A64_X19, A64_X20, A64_SP, 16);
    a64_emit(&emitter, 0xD65F03C0u); /* ret */

    a64_apply_fixups(&emitter, op_words, block->count,
                     exit_word, standalone_epilogue_word);

    if (emitter.failed ||
        !vm_jit_code_publish(emitter.words, emitter.count, out)) {
        return 0;
    }

    out->chain_entry =
        (uint8_t *)out->mapping + chain_entry_word * sizeof(uint32_t);
    return 1;
}

#else

static int vm_jit_arm64_available(void) {
    return 0;
}

static int vm_jit_arm64_supports_opcode(uint8_t op) {
    (void)op;
    return 0;
}

static int vm_jit_arm64_terminates_block(uint8_t op) {
    (void)op;
    return 1;
}

static int vm_jit_arm64_compile(const VmJitBlock *block,
                                const VmJitMemoryOps *memory,
                                VmJitCode *out) {
    (void)block;
    (void)memory;
    (void)out;
    return 0;
}

static int vm_jit_arm64_compile_trampoline(VmJitCode *out,
                                           VmJitTrampolineFn *enter_out,
                                           void **exit_out) {
    (void)out;
    (void)enter_out;
    (void)exit_out;
    return 0;
}

#endif

const VmJitBackend *vm_jit_arm64_backend(void) {
    static const VmJitBackend backend = {
        .name = "arm64-tier1",
        .available = vm_jit_arm64_available,
        .supports_opcode = vm_jit_arm64_supports_opcode,
        .terminates_block = vm_jit_arm64_terminates_block,
        .compile = vm_jit_arm64_compile,
        .compile_trampoline = vm_jit_arm64_compile_trampoline,
        .memory_ops = vm_jit_arm64_memory_ops,
    };
    return &backend;
}
