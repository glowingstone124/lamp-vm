#include "x86_64_internal.h"

#if defined(__x86_64__)

static int vm_jit_x86_64_available(void) {
    return sizeof(void *) == 8u && sizeof(size_t) == 8u;
}

static int vm_jit_x86_64_supports_opcode(uint8_t op) {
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

static int vm_jit_x86_64_terminates_block(uint8_t op) {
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

static int x64_op_unconditionally_overwrites_flags(uint8_t op,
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

static int x64_op_reads_flags(uint8_t op, int use_inline_fast_mem) {
    if (x64_is_conditional_branch(op)) {
        return 1;
    }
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

static void x64_analyze_block(const VmJitBlock *block,
                              int use_inline_fast_mem,
                              uint8_t *is_target,
                              uint8_t *flags_live_in,
                              uint8_t *flags_live_out,
                              X64RegCache *reg_cache) {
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

    for (uint32_t i = 0u; i < block->count; i++) {
        vm_addr_t target_ip = 0u;
        uint32_t target_idx = 0u;
        if (x64_is_branch(block->ops[i].op) &&
            x64_direct_branch_target(&block->ops[i], &target_ip) &&
            x64_find_block_target(block, target_ip, &target_idx)) {
            is_target[target_idx] = 1u;
            if (target_idx <= i) {
                for (uint32_t k = target_idx; k <= i; k++) {
                    in_loop[k] = 1u;
                }
            }
        }
    }

    for (uint32_t iter = 0u; iter < 4u; iter++) {
        int changed = 0;
        for (int idx = (int)block->count - 1; idx >= 0; idx--) {
            const uint32_t i = (uint32_t)idx;
            const VM_DecodedOp *op = &block->ops[i];
            uint8_t out_live = 0u;

            if (op->op == OP_JMP || op->op == OP_RJMP) {
                vm_addr_t target_ip = 0u;
                uint32_t target_idx = 0u;
                if (x64_direct_branch_target(op, &target_ip) &&
                    x64_find_block_target(block, target_ip, &target_idx)) {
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
                if (x64_is_conditional_branch(op->op)) {
                    vm_addr_t target_ip = 0u;
                    uint32_t target_idx = 0u;
                    if (x64_direct_branch_target(op, &target_ip) &&
                        x64_find_block_target(block, target_ip, &target_idx)) {
                        out_live |= flags_live_in[target_idx];
                    } else {
                        out_live = 1u;
                    }
                }
            }

            uint8_t in_live = out_live;
            if (x64_op_unconditionally_overwrites_flags(op->op,
                                                        use_inline_fast_mem)) {
                in_live = 0u;
            }
            if (x64_op_reads_flags(op->op, use_inline_fast_mem)) {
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

    for (uint32_t s = 0u; s < X64_MAX_CACHED_REGS; s++) {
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

static void x64_emit_prologue(X64Emitter *e) {
    /* 6 pushes (48 bytes) + sub rsp, 8 -> 16-byte aligned RSP before calls. */
    x64_emit_push_r64(e, X64_RBP);
    x64_emit_mov_r64_r64(e, X64_RBP, X64_RSP);
    x64_emit_push_r64(e, X64_RBX);
    x64_emit_push_r64(e, X64_R12);
    x64_emit_push_r64(e, X64_R13);
    x64_emit_push_r64(e, X64_R14);
    x64_emit_push_r64(e, X64_R15);
    x64_emit_sub_r64_imm32(e, X64_RSP, 8);
}

static void x64_emit_epilogue(X64Emitter *e) {
    x64_emit_mov_r32_r32(e, X64_RAX, X64_R13);
    x64_emit_add_r64_imm32(e, X64_RSP, 8);
    x64_emit_pop_r64(e, X64_R15);
    x64_emit_pop_r64(e, X64_R14);
    x64_emit_pop_r64(e, X64_R13);
    x64_emit_pop_r64(e, X64_R12);
    x64_emit_pop_r64(e, X64_RBX);
    x64_emit_pop_r64(e, X64_RBP);
    x64_emit_ret(e);
}

static int vm_jit_x86_64_compile_trampoline(VmJitCode *out,
                                            VmJitTrampolineFn *enter_out,
                                            void **exit_out) {
    X64Emitter e;
    size_t exit_offset;

    if (!out || !enter_out || !exit_out) {
        return 0;
    }
    memset(&e, 0, sizeof(e));

    /*
     * enter(RDI = vm, RSI = cpu, RDX = ctx, RCX = chain_entry)
     */
    x64_emit_prologue(&e);
    x64_emit_mov_r64_r64(&e, X64_R12, X64_RDI);
    x64_emit_mov_r64_r64(&e, X64_RBX, X64_RSI);
    x64_emit_xor_r32_r32(&e, X64_R13, X64_R13);
    x64_emit_mov_r64_r64(&e, X64_R14, X64_RDX);
    x64_emit_jmp_r64(&e, X64_RCX);

    /* Shared exit trampoline target: restores callee-saved regs and returns R13D */
    exit_offset = e.count;
    x64_emit_epilogue(&e);

    if (e.failed || !vm_jit_code_publish_bytes(e.bytes, e.count, out)) {
        return 0;
    }

    memcpy(enter_out, &out->mapping, sizeof(*enter_out));
    *exit_out = (uint8_t *)out->mapping + exit_offset;
    return 1;
}

static int vm_jit_x86_64_compile(const VmJitBlock *block,
                                 const VmJitMemoryOps *memory,
                                 VmJitCode *out) {
    X64Emitter e;
    size_t op_offsets[VM_JIT_BLOCK_MAX_OPS];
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

    const VmJitMemoryOps *default_mem = vm_jit_x86_64_memory_ops();
    const int use_inline_fast_mem =
        memory->read8 == default_mem->read8 &&
        memory->read32 == default_mem->read32 &&
        memory->write8 == default_mem->write8 &&
        memory->write32 == default_mem->write32;

    memset(&e, 0, sizeof(e));
    e.memory = memory;
    e.code_page_pa = block->host_pa & ~VM_RAM_PAGE_MASK;
    e.use_inline_fast_mem = use_inline_fast_mem;

    x64_analyze_block(block, use_inline_fast_mem,
                      is_target, flags_live_in, flags_live_out,
                      &e.reg_cache);

    /* Standalone C-callable entry (offset 0) */
    const VmJitRuntimeContext *empty_ctx = vm_jit_empty_context();
    x64_emit_prologue(&e);
    x64_emit_mov_r64_r64(&e, X64_R12, X64_RDI);
    x64_emit_mov_r64_r64(&e, X64_RBX, X64_RSI);
    x64_emit_xor_r32_r32(&e, X64_R13, X64_R13);
    x64_emit_mov_r64_imm64(&e, X64_R14, (uint64_t)(uintptr_t)empty_ctx);

    /* Fast chained entry point */
    const size_t chain_entry_offset = e.count;
    x64_emit_load_cached_regs(&e);

    int block_fell_through = 1;
    for (uint32_t i = 0u; i < block->count && !e.failed; ++i) {
        const VM_DecodedOp *op = &block->ops[i];

        if (is_target[i]) {
            x64_emit_flush_pending_ops(&e);
        }
        op_offsets[i] = e.count;

        if (i + 1u < block->count && !is_target[i + 1u] &&
            x64_try_emit_fused(&e, block, i, op_offsets, flags_live_in)) {
            op_offsets[i + 1u] = e.count;
            i++;
            continue;
        }

        if (!x64_is_branch(op->op)) {
            e.omit_flags = (flags_live_out[i] == 0u);
            x64_emit_one(&e, op);
            if (vm_jit_x86_64_terminates_block(op->op)) {
                block_fell_through = 0;
            }
            continue;
        }

        /* Non-fused branch instruction */
        vm_addr_t target_ip = 0u;
        uint32_t target_index = 0u;
        if (!x64_direct_branch_target(op, &target_ip)) {
            e.failed = 1;
            break;
        }
        const int target_in_block =
            x64_find_block_target(block, target_ip, &target_index);

        e.pending_ops++;
        x64_emit_flush_pending_ops(&e);

        const int is_uncond = (op->op == OP_JMP || op->op == OP_RJMP);

        /* 1. Intra-block backedge */
        if (target_in_block && target_index <= i) {
            size_t skip_br = SIZE_MAX;
            if (!is_uncond) {
                skip_br = x64_emit_flags_jcc(&e, op->op, 1);
            }
            x64_emit_cmp_r32_imm32(&e, X64_R13,
                                   (int32_t)VM_JIT_NATIVE_LOOP_BUDGET);
            x64_emit_jcc_to(&e, X64_CC_C, op_offsets[target_index]);

            X64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = X64_STUB_BACKEDGE_EXIT;
            stub.op_ip = op->ip;
            stub.target_ip = target_ip;
            const uint32_t stub_idx = x64_add_stub(&e, &stub);
            const size_t budget_br = x64_emit_jmp_rel32(&e);
            x64_add_fixup(&e, X64_FIXUP_TARGET_STUB, budget_br, stub_idx);

            if (!is_uncond) {
                x64_patch_rel32_to(&e, skip_br, e.count);
            } else {
                block_fell_through = 0;
            }
            continue;
        }

        /* 2. Intra-block forward branch */
        if (target_in_block) {
            if (is_uncond) {
                const size_t disp = x64_emit_jmp_rel32(&e);
                x64_add_fixup(&e, X64_FIXUP_TARGET_OP, disp, target_index);
                block_fell_through = 0;
            } else {
                const size_t disp = x64_emit_flags_jcc(&e, op->op, 0);
                x64_add_fixup(&e, X64_FIXUP_TARGET_OP, disp, target_index);
            }
            continue;
        }

        /* 3. External branch */
        if (is_uncond) {
            x64_emit_chain_const(&e, target_ip, op->ip);
            block_fell_through = 0;
        } else {
            X64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = X64_STUB_COND_EXT_EXIT;
            stub.op_ip = op->ip;
            stub.target_ip = target_ip;
            const uint32_t stub_idx = x64_add_stub(&e, &stub);
            const size_t disp = x64_emit_flags_jcc(&e, op->op, 0);
            x64_add_fixup(&e, X64_FIXUP_TARGET_STUB, disp, stub_idx);
        }
    }

    if (block_fell_through && !e.failed) {
        const VM_DecodedOp *last_op = &block->ops[block->count - 1u];
        x64_emit_flush_pending_ops(&e);
        x64_emit_chain_const(&e,
                             last_op->ip + (vm_addr_t)sizeof(uint64_t),
                             last_op->ip);
    }

    x64_emit_cold_stubs(&e);

    /* Common exit_to_c */
    const size_t exit_offset = e.count;
    x64_emit_mov_r64_m64(&e, X64_RAX, X64_R14, (int32_t)VM_JIT_CTX_EXIT_OFFSET);
    x64_emit_test_r64_r64(&e, X64_RAX, X64_RAX);
    const size_t standalone_br = x64_emit_jcc_rel32(&e, X64_CC_Z);
    x64_emit_jmp_r64(&e, X64_RAX);

    /* Standalone epilogue */
    x64_patch_rel32_to(&e, standalone_br, e.count);
    x64_emit_epilogue(&e);

    x64_apply_fixups(&e, op_offsets, block->count, exit_offset);

    if (e.failed || !vm_jit_code_publish_bytes(e.bytes, e.count, out)) {
        return 0;
    }

    out->chain_entry = (uint8_t *)out->mapping + chain_entry_offset;
    return 1;
}

#else

static int vm_jit_x86_64_available(void) {
    return 0;
}

static int vm_jit_x86_64_supports_opcode(uint8_t op) {
    (void)op;
    return 0;
}

static int vm_jit_x86_64_terminates_block(uint8_t op) {
    (void)op;
    return 1;
}

static int vm_jit_x86_64_compile(const VmJitBlock *block,
                                 const VmJitMemoryOps *memory,
                                 VmJitCode *out) {
    (void)block;
    (void)memory;
    (void)out;
    return 0;
}

static int vm_jit_x86_64_compile_trampoline(VmJitCode *out,
                                            VmJitTrampolineFn *enter_out,
                                            void **exit_out) {
    (void)out;
    (void)enter_out;
    (void)exit_out;
    return 0;
}

#endif

const VmJitBackend *vm_jit_x86_64_backend(void) {
    static const VmJitBackend backend = {
        .name = "x86_64-tier1",
        .available = vm_jit_x86_64_available,
        .supports_opcode = vm_jit_x86_64_supports_opcode,
        .terminates_block = vm_jit_x86_64_terminates_block,
        .compile = vm_jit_x86_64_compile,
        .compile_trampoline = vm_jit_x86_64_compile_trampoline,
        .memory_ops = vm_jit_x86_64_memory_ops,
    };
    return &backend;
}
