#include "x86_64_internal.h"

#if defined(__x86_64__)

static void x64_emit_addr_reg_imm(X64Emitter *e,
                                  unsigned base_guest_reg,
                                  int32_t immediate,
                                  unsigned out_reg) {
    const unsigned base = x64_read_guest_reg(e, base_guest_reg, out_reg);
    if (immediate == 0) {
        x64_emit_mov_r32_r32(e, out_reg, base);
    } else {
        x64_emit_lea_r32_disp(e, out_reg, base, immediate);
    }
}

static void x64_emit_addr_indexed(X64Emitter *e,
                                  unsigned base_guest_reg,
                                  unsigned idx_guest_reg,
                                  int32_t immediate,
                                  unsigned out_reg) {
    const unsigned base = x64_read_guest_reg(e, base_guest_reg, X64_RAX);
    const unsigned idx = x64_read_guest_reg(e, idx_guest_reg, X64_RCX);
    x64_emit_lea_r32_sib(e, out_reg, base, idx, immediate);
}

/*
 * Inline Fast-TLB probe for guest address in R8 (zero-extended 32-bit).
 * Clobbers RAX, RCX, RDX; on hit, leaves 64-bit addend in RAX.
 * Preserves R8, RSI, RDI, and all cached guest registers.
 */
static void x64_emit_fast_tlb_probe(X64Emitter *e,
                                    unsigned align_mask,
                                    int is_write,
                                    uint32_t stub_idx) {
    if (align_mask != 0u) {
        x64_emit_test_r32_imm32(e, X64_R8, align_mask);
        const size_t align_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
        x64_add_fixup(e, X64_FIXUP_TARGET_STUB, align_br, stub_idx);
    }

    x64_emit_mov_r32_r32(e, X64_RDX, X64_R8);
    x64_emit_shift_r32_imm8(e, 5u, X64_RDX, VM_RAM_PAGE_SHIFT); /* edx = vpn */
    x64_emit_mov_r32_r32(e, X64_RCX, X64_RDX);
    x64_emit_and_r32_imm32(e, X64_RCX, VM_JIT_FAST_TLB_MASK);
    x64_emit_shift_r32_imm8(e, 4u, X64_RCX, 4u); /* * 16 */

    const int32_t vpn_disp =
        (int32_t)(VM_JIT_CTX_FAST_TLB_OFFSET + (is_write ? 4u : 0u));
    x64_emit_cmp_sib32_r32(e, X64_R14, X64_RCX, vpn_disp, X64_RDX);
    const size_t tlb_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, tlb_br, stub_idx);

    x64_emit_mov_r64_sib64(e, X64_RAX, X64_R14, X64_RCX,
                           (int32_t)(VM_JIT_CTX_FAST_TLB_OFFSET + 8u));
}

static void x64_emit_load(X64Emitter *e,
                          const VM_DecodedOp *op,
                          X64StubKind stub_kind,
                          unsigned align_mask,
                          int indexed) {
    if (!x64_guest_reg_valid(op->rd) ||
        !x64_guest_reg_valid(op->rs1) ||
        (indexed && !x64_guest_reg_valid(op->rs2))) {
        e->failed = 1;
        return;
    }

    if (indexed) {
        x64_emit_addr_indexed(e, op->rs1, op->rs2, op->imm, X64_R8);
    } else {
        x64_emit_addr_reg_imm(e, op->rs1, op->imm, X64_R8);
    }

    const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);

    if (!e->use_inline_fast_mem) {
        x64_emit_flush_dirty_regs(e);
        x64_emit_guest_position(e, op);
        x64_emit_mov_r32_r32(e, X64_RDX, X64_R8);
        x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
        x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
        if (stub_kind == X64_STUB_LOAD8 || stub_kind == X64_STUB_LOADS8) {
            VmJitRead8Fn helper = e->memory->read8;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        } else if (stub_kind == X64_STUB_LOAD16 ||
                   stub_kind == X64_STUB_LOADS16) {
            VmJitRead16Fn helper = e->memory->read16
                ? e->memory->read16 : vm_jit_mem_read16;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        } else {
            VmJitRead32Fn helper = e->memory->read32;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        }
        x64_emit_call_r64(e, X64_RAX);
        x64_emit_reload_caller_saved_cached_regs(e);
        if (stub_kind == X64_STUB_LOADS8) {
            x64_emit_movsx_r32_r8(e, dst, X64_RAX);
        } else if (stub_kind == X64_STUB_LOADS16) {
            x64_emit_movsx_r32_r16(e, dst, X64_RAX);
        } else {
            x64_emit_mov_r32_r32(e, dst, X64_RAX);
        }
        x64_commit_guest_reg(e, op->rd, dst);
        x64_emit_logic_flags(e, dst);
        return;
    }

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = stub_kind;
    stub.op_ip = op->ip;
    stub.ops_to_add = e->pending_ops + 1u;
    stub.rd = op->rd;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    x64_emit_fast_tlb_probe(e, align_mask, 0, stub_idx);

    switch (stub_kind) {
        case X64_STUB_LOAD8:
            x64_emit_movzx_r32_sib8(e, dst, X64_RAX, X64_R8);
            break;
        case X64_STUB_LOADS8:
            x64_emit_movsx_r32_sib8(e, dst, X64_RAX, X64_R8);
            break;
        case X64_STUB_LOAD16:
            x64_emit_movzx_r32_sib16(e, dst, X64_RAX, X64_R8);
            break;
        case X64_STUB_LOADS16:
            x64_emit_movsx_r32_sib16(e, dst, X64_RAX, X64_R8);
            break;
        case X64_STUB_LOAD32:
            x64_emit_mov_r32_sib32(e, dst, X64_RAX, X64_R8, 0);
            break;
        default:
            e->failed = 1;
            return;
    }
    x64_commit_guest_reg(e, op->rd, dst);
    if (!e->failed) {
        e->stubs[stub_idx].resume_offset = e->count;
    }
    x64_emit_logic_flags(e, dst);
}

static void x64_emit_store(X64Emitter *e,
                           const VM_DecodedOp *op,
                           X64StubKind stub_kind,
                           unsigned align_mask,
                           int indexed) {
    if (!x64_guest_reg_valid(op->rd) ||
        !x64_guest_reg_valid(op->rs1) ||
        (indexed && !x64_guest_reg_valid(op->rs2))) {
        e->failed = 1;
        return;
    }

    if (indexed) {
        x64_emit_addr_indexed(e, op->rs1, op->rs2, op->imm, X64_R8);
    } else {
        x64_emit_addr_reg_imm(e, op->rs1, op->imm, X64_R8);
    }
    const unsigned val_reg = x64_read_guest_reg(e, op->rd, X64_RSI);

    if (!e->use_inline_fast_mem) {
        x64_emit_flush_dirty_regs(e);
        x64_emit_guest_position(e, op);
        x64_emit_mov_r32_r32(e, X64_RDX, X64_R8);
        x64_emit_mov_r32_r32(e, X64_RCX, val_reg);
        x64_emit_mov_r32_imm32(e, X64_R8, e->code_page_pa);
        x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
        x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
        if (stub_kind == X64_STUB_STORE8) {
            VmJitWrite8Fn helper = e->memory->write8;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        } else if (stub_kind == X64_STUB_STORE16) {
            VmJitWrite16Fn helper = e->memory->write16
                ? e->memory->write16 : vm_jit_mem_write16;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        } else {
            VmJitWrite32Fn helper = e->memory->write32;
            x64_emit_function_address(e, X64_RAX, &helper, sizeof(helper));
        }
        x64_emit_call_r64(e, X64_RAX);
        e->pending_ops++;
        x64_emit_flush_pending_ops(e);
        x64_emit_test_r32_r32(e, X64_RAX, X64_RAX);
        const size_t exit_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
        x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
        x64_emit_reload_caller_saved_cached_regs(e);
        return;
    }

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = stub_kind;
    stub.op_ip = op->ip;
    stub.ops_to_add = e->pending_ops + 1u;
    stub.val_reg = (uint8_t)val_reg;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    x64_emit_fast_tlb_probe(e, align_mask, 1, stub_idx);

    switch (stub_kind) {
        case X64_STUB_STORE8:
            x64_emit_mov_sib8_r8(e, X64_RAX, X64_R8, val_reg);
            break;
        case X64_STUB_STORE16:
            x64_emit_mov_sib16_r16(e, X64_RAX, X64_R8, val_reg);
            break;
        case X64_STUB_STORE32:
            x64_emit_mov_sib32_r32(e, X64_RAX, X64_R8, val_reg);
            break;
        default:
            e->failed = 1;
            return;
    }
    if (!e->failed) {
        e->stubs[stub_idx].resume_offset = e->count;
    }
}

/*
 * Emit a pure ALU/move/shift/mul/cpuid op's core computation WITHOUT updating
 * VCPU::flags. Returns:
 *   flags_mode: 1=arith (CF/ZF/SF/OF live in EFLAGS),
 *               2=logic (32-bit result written to *res_reg_out, never RSI),
 *               0=not handled here.
 */
static int x64_emit_alu_body(X64Emitter *e,
                             const VM_DecodedOp *op,
                             int set_eflags,
                             unsigned *res_reg_out) {
    switch (op->op) {
        case OP_MOVI: {
            if (!x64_guest_reg_valid(op->rd)) {
                e->failed = 1;
                return 0;
            }
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            if (op->imm == 0) {
                x64_emit_xor_r32_r32(e, dst, dst);
            } else {
                x64_emit_mov_r32_imm32(e, dst, (uint32_t)op->imm);
            }
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_MOV: {
            if (!x64_guest_reg_valid(op->rd) || !x64_guest_reg_valid(op->rs1)) {
                e->failed = 1;
                return 0;
            }
            const unsigned src = x64_read_guest_reg(e, op->rs1, X64_RAX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_r32(e, dst, src);
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_AND:
        case OP_OR:
        case OP_XOR: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1) ||
                !x64_guest_reg_valid(op->rs2)) {
                e->failed = 1;
                return 0;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            unsigned rhs = x64_read_guest_reg(e, op->rs2, X64_RCX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);

            /* 3-address LEA shortcut for ADD when flags are dead. */
            if (op->op == OP_ADD && !set_eflags &&
                dst != lhs && dst != rhs) {
                x64_emit_lea_r32_sib(e, dst, lhs, rhs, 0);
                x64_commit_guest_reg(e, op->rd, dst);
                *res_reg_out = dst;
                return 1;
            }

            if (dst == rhs && dst != lhs) {
                x64_emit_mov_r32_r32(e, X64_RCX, rhs);
                rhs = X64_RCX;
            }
            x64_emit_mov_r32_r32(e, dst, lhs);
            switch (op->op) {
                case OP_ADD:
                    x64_emit_add_r32_r32(e, dst, rhs);
                    x64_commit_guest_reg(e, op->rd, dst);
                    *res_reg_out = dst;
                    return 1;
                case OP_SUB:
                    x64_emit_sub_r32_r32(e, dst, rhs);
                    x64_commit_guest_reg(e, op->rd, dst);
                    *res_reg_out = dst;
                    return 1;
                case OP_MUL:
                    x64_emit_imul_r32_r32(e, dst, rhs);
                    break;
                case OP_AND:
                    x64_emit_and_r32_r32(e, dst, rhs);
                    break;
                case OP_OR:
                    x64_emit_or_r32_r32(e, dst, rhs);
                    break;
                case OP_XOR:
                    x64_emit_xor_r32_r32(e, dst, rhs);
                    break;
                default:
                    e->failed = 1;
                    return 0;
            }
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_INC:
        case OP_ADDI:
        case OP_SUBI: {
            if (!x64_guest_reg_valid(op->rd) ||
                (op->op != OP_INC && !x64_guest_reg_valid(op->rs1))) {
                e->failed = 1;
                return 0;
            }
            const unsigned src_guest = (op->op == OP_INC) ? op->rd : op->rs1;
            const unsigned lhs = x64_read_guest_reg(e, src_guest, X64_RAX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            const int32_t imm = (op->op == OP_INC) ? 1 : op->imm;

            if (!set_eflags && dst != lhs) {
                if (op->op != OP_SUBI) {
                    x64_emit_lea_r32_disp(e, dst, lhs, imm);
                    x64_commit_guest_reg(e, op->rd, dst);
                    *res_reg_out = dst;
                    return 1;
                }
                if (imm != INT32_MIN) {
                    x64_emit_lea_r32_disp(e, dst, lhs, -imm);
                    x64_commit_guest_reg(e, op->rd, dst);
                    *res_reg_out = dst;
                    return 1;
                }
            }

            x64_emit_mov_r32_r32(e, dst, lhs);
            if (op->op == OP_SUBI) {
                x64_emit_sub_r32_imm32(e, dst, imm);
            } else {
                x64_emit_add_r32_imm32(e, dst, imm);
            }
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 1;
        }
        case OP_CMP:
        case OP_CMPI: {
            if (!x64_guest_reg_valid(op->rd) ||
                (op->op == OP_CMP && !x64_guest_reg_valid(op->rs1))) {
                e->failed = 1;
                return 0;
            }
            if (!set_eflags) {
                *res_reg_out = X64_RDI;
                return 1;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rd, X64_RAX);
            if (op->op == OP_CMP) {
                const unsigned rhs = x64_read_guest_reg(e, op->rs1, X64_RCX);
                x64_emit_cmp_r32_r32(e, lhs, rhs);
            } else {
                x64_emit_cmp_r32_imm32(e, lhs, op->imm);
            }
            *res_reg_out = X64_RDI;
            return 1;
        }
        case OP_ANDI:
        case OP_ORI:
        case OP_XORI: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1)) {
                e->failed = 1;
                return 0;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_r32(e, dst, lhs);
            if (op->op == OP_ANDI) {
                x64_emit_and_r32_imm32(e, dst, (uint32_t)op->imm);
            } else if (op->op == OP_ORI) {
                x64_emit_or_r32_imm32(e, dst, (uint32_t)op->imm);
            } else {
                x64_emit_xor_r32_imm32(e, dst, (uint32_t)op->imm);
            }
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_NOT: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1)) {
                e->failed = 1;
                return 0;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_r32(e, dst, lhs);
            x64_emit_not_r32(e, dst);
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_SHL:
        case OP_SHR:
        case OP_SAR:
        case OP_ROL:
        case OP_ROR: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1) ||
                !x64_guest_reg_valid(op->rs2)) {
                e->failed = 1;
                return 0;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            const unsigned rhs = x64_read_guest_reg(e, op->rs2, X64_RCX);
            x64_emit_mov_r32_r32(e, X64_RCX, rhs);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_r32(e, dst, lhs);
            unsigned ext;
            switch (op->op) {
                case OP_SHL: ext = 4u; break;
                case OP_SHR: ext = 5u; break;
                case OP_SAR: ext = 7u; break;
                case OP_ROL: ext = 0u; break;
                case OP_ROR: ext = 1u; break;
                default:
                    e->failed = 1;
                    return 0;
            }
            x64_emit_shift_r32_cl(e, ext, dst);
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_SHLI:
        case OP_SHRI:
        case OP_ROLI:
        case OP_RORI: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1)) {
                e->failed = 1;
                return 0;
            }
            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            const uint8_t sh = (uint8_t)((uint32_t)op->imm & 31u);
            x64_emit_mov_r32_r32(e, dst, lhs);
            unsigned ext;
            switch (op->op) {
                case OP_SHLI: ext = 4u; break;
                case OP_SHRI: ext = 5u; break;
                case OP_ROLI: ext = 0u; break;
                case OP_RORI: ext = 1u; break;
                default:
                    e->failed = 1;
                    return 0;
            }
            x64_emit_shift_r32_imm8(e, ext, dst, sh);
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        case OP_CPUID: {
            if (!x64_guest_reg_valid(op->rd)) {
                e->failed = 1;
                return 0;
            }
            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_m32(e, dst, X64_RBX,
                                 (int32_t)offsetof(VCPU, core_id));
            x64_commit_guest_reg(e, op->rd, dst);
            *res_reg_out = dst;
            return 2;
        }
        default:
            return 0;
    }
}

static void x64_emit_materialize_flags(X64Emitter *e,
                                       int flags_mode,
                                       unsigned res_reg) {
    const int saved = e->omit_flags;
    e->omit_flags = 0;
    if (flags_mode == 1) {
        x64_emit_arithmetic_flags(e);
    } else if (flags_mode == 2) {
        x64_emit_logic_flags(e, res_reg);
    }
    e->omit_flags = saved;
}

static int x64_can_fuse_pair(uint8_t prod_op, uint8_t br_op) {
    if (!x64_is_conditional_branch(br_op)) {
        return 0;
    }
    switch (prod_op) {
        case OP_ADD:
        case OP_ADDI:
        case OP_INC:
        case OP_SUB:
        case OP_SUBI:
        case OP_CMP:
        case OP_CMPI:
            return 1;
        case OP_MOV:
        case OP_MOVI:
        case OP_MUL:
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
            return br_op == OP_JZ || br_op == OP_JNZ ||
                   br_op == OP_RJZ || br_op == OP_RJNZ;
        default:
            return 0;
    }
}

int x64_try_emit_fused(X64Emitter *e,
                       const VmJitBlock *block,
                       uint32_t index,
                       const size_t *op_offsets,
                       const uint8_t *flags_live_in) {
    if (index + 1u >= block->count) {
        return 0;
    }
    const VM_DecodedOp *prod = &block->ops[index];
    const VM_DecodedOp *br = &block->ops[index + 1u];
    if (!x64_can_fuse_pair(prod->op, br->op)) {
        return 0;
    }

    vm_addr_t target_ip = 0u;
    uint32_t target_index = 0u;
    if (!x64_direct_branch_target(br, &target_ip)) {
        return 0;
    }
    const int target_in_block =
        x64_find_block_target(block, target_ip, &target_index);

    unsigned res_reg = X64_RDI;
    const int flags_mode = x64_emit_alu_body(e, prod, 1, &res_reg);
    if (flags_mode == 0 || e->failed) {
        return 0;
    }

    /* Flush batched instruction counter using LEA (preserves EFLAGS!). */
    e->pending_ops += 2u;
    x64_emit_flush_pending_ops(e);

    const int is_logic = (flags_mode == 2);
    unsigned cc;
    if (is_logic) {
        /* Shifts/rotates/mul/mov/not don't reliably set ZF; test res_reg. */
        x64_emit_test_r32_r32(e, res_reg, res_reg);
        cc = (br->op == OP_JZ || br->op == OP_RJZ) ? X64_CC_Z : X64_CC_NZ;
    } else {
        cc = x64_fused_cc(br->op);
    }

    const int live_taken =
        target_in_block ? (flags_live_in[target_index] != 0u) : 1;
    const int live_fallthrough =
        (index + 2u < block->count) ? (flags_live_in[index + 2u] != 0u) : 1;

    /* 1. Intra-block backedge */
    if (target_in_block && target_index <= index) {
        /* Skip backedge when guest condition is FALSE (preserves EFLAGS). */
        const size_t skip_br = x64_emit_jcc_rel32(e, cc ^ 1u);

        if (live_taken) {
            x64_emit_materialize_flags(e, flags_mode, res_reg);
        }

        /* Taken backedge: check loop budget and branch straight to loop head! */
        x64_emit_cmp_r32_imm32(e, X64_R13, (int32_t)VM_JIT_NATIVE_LOOP_BUDGET);
        x64_emit_jcc_to(e, X64_CC_C, op_offsets[target_index]);

        /* Budget reached -> jump to cold backedge exit stub */
        X64ColdStub stub;
        memset(&stub, 0, sizeof(stub));
        stub.kind = X64_STUB_BACKEDGE_EXIT;
        stub.op_ip = br->ip;
        stub.target_ip = target_ip;
        const uint32_t stub_idx = x64_add_stub(e, &stub);
        const size_t budget_br = x64_emit_jmp_rel32(e);
        x64_add_fixup(e, X64_FIXUP_TARGET_STUB, budget_br, stub_idx);

        /* Fallthrough (EFLAGS/res_reg still intact!) */
        x64_patch_rel32_to(e, skip_br, e->count);
        if (live_fallthrough) {
            x64_emit_materialize_flags(e, flags_mode, res_reg);
        }
        return 1;
    }

    /* 2. Intra-block forward branch */
    if (target_in_block) {
        if (!live_taken) {
            const size_t fwd_br = x64_emit_jcc_rel32(e, cc);
            x64_add_fixup(e, X64_FIXUP_TARGET_OP, fwd_br, target_index);
            if (live_fallthrough) {
                x64_emit_materialize_flags(e, flags_mode, res_reg);
            }
        } else if (!live_fallthrough) {
            const size_t skip_br = x64_emit_jcc_rel32(e, cc ^ 1u);
            x64_emit_materialize_flags(e, flags_mode, res_reg);
            const size_t fwd_br = x64_emit_jmp_rel32(e);
            x64_add_fixup(e, X64_FIXUP_TARGET_OP, fwd_br, target_index);
            x64_patch_rel32_to(e, skip_br, e->count);
        } else {
            /* Both paths need materialized flags: save condition in SIL. */
            x64_emit_setcc(e, cc, X64_RSI);
            x64_emit_materialize_flags(e, flags_mode, res_reg);
            x64_emit_movzx_r32_r8(e, X64_RSI, X64_RSI);
            x64_emit_test_r32_r32(e, X64_RSI, X64_RSI);
            const size_t fwd_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
            x64_add_fixup(e, X64_FIXUP_TARGET_OP, fwd_br, target_index);
        }
        return 1;
    }

    /* 3. External conditional branch (materializes & chains in cold stub!) */
    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = X64_STUB_COND_EXT_EXIT;
    stub.op_ip = br->ip;
    stub.target_ip = target_ip;
    stub.flags_mode = (uint8_t)flags_mode;
    stub.flags_res_reg = (uint8_t)res_reg;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    const size_t ext_br = x64_emit_jcc_rel32(e, cc);
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, ext_br, stub_idx);

    if (live_fallthrough) {
        x64_emit_materialize_flags(e, flags_mode, res_reg);
    }
    return 1;
}

static void x64_emit_call_op(X64Emitter *e, const VM_DecodedOp *op) {
    const int is_indirect = (op->op == OP_CALLR);
    vm_addr_t target_ip = 0u;
    if (is_indirect) {
        if (!x64_guest_reg_valid(op->rd)) {
            e->failed = 1;
            return;
        }
        const unsigned src = x64_read_guest_reg(e, op->rd, X64_RSI);
        x64_emit_mov_r32_r32(e, X64_RSI, src);
    } else if (op->op == OP_CALL) {
        target_ip = (vm_addr_t)op->imm;
    } else {
        target_ip = x64_relative_target(op);
    }

    e->pending_ops++;
    x64_emit_flush_pending_ops(e);

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = is_indirect ? X64_STUB_CALLR : X64_STUB_CALL;
    stub.op_ip = op->ip;
    stub.target_ip = target_ip;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    /* Fast path: decrement csp, check bounds, write return address via fast_tlb */
    x64_emit_mov_r32_m32(e, X64_RDI, X64_RBX, (int32_t)offsetof(VCPU, csp));
    x64_emit_sub_r32_imm32(e, X64_RDI, 1);
    x64_emit_cmp_r32_imm32(e, X64_RDI, (int32_t)CALL_STACK_SIZE);
    const size_t ovf_br = x64_emit_jcc_rel32(e, X64_CC_NC); /* jae */
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, ovf_br, stub_idx);

    x64_emit_mov_r32_r32(e, X64_RAX, X64_RDI);
    x64_emit_shift_r32_imm8(e, 4u, X64_RAX, 3u);
    x64_emit_mov_r32_m32(e, X64_R8, X64_RBX,
                         (int32_t)offsetof(VCPU, call_stack_base));
    x64_emit_add_r32_r32(e, X64_R8, X64_RAX);

    x64_emit_fast_tlb_probe(e, 7u, 1, stub_idx);

    x64_emit_mov_r32_imm32(e, X64_RDX,
                           op->ip + (vm_addr_t)sizeof(uint64_t));
    x64_emit_mov_sib64_r64(e, X64_RAX, X64_R8, X64_RDX);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, csp), X64_RDI);

    if (is_indirect) {
        x64_emit_chain_reg(e, X64_RSI, op->ip);
    } else {
        x64_emit_chain_const(e, target_ip, op->ip);
    }
}

static void x64_emit_ret_op(X64Emitter *e, const VM_DecodedOp *op) {
    e->pending_ops++;
    x64_emit_flush_pending_ops(e);

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = X64_STUB_RET;
    stub.op_ip = op->ip;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    x64_emit_mov_r32_m32(e, X64_RDI, X64_RBX, (int32_t)offsetof(VCPU, csp));
    x64_emit_cmp_r32_imm32(e, X64_RDI, (int32_t)CALL_STACK_SIZE);
    const size_t udf_br = x64_emit_jcc_rel32(e, X64_CC_NC); /* jae */
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, udf_br, stub_idx);

    x64_emit_mov_r32_r32(e, X64_RAX, X64_RDI);
    x64_emit_shift_r32_imm8(e, 4u, X64_RAX, 3u);
    x64_emit_mov_r32_m32(e, X64_R8, X64_RBX,
                         (int32_t)offsetof(VCPU, call_stack_base));
    x64_emit_add_r32_r32(e, X64_R8, X64_RAX);

    x64_emit_fast_tlb_probe(e, 7u, 0, stub_idx);

    x64_emit_mov_r32_sib32(e, X64_RSI, X64_RAX, X64_R8, 0);
    x64_emit_add_r32_imm32(e, X64_RDI, 1);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, csp), X64_RDI);

    x64_emit_chain_reg(e, X64_RSI, op->ip);
}

static void x64_emit_push_op(X64Emitter *e, const VM_DecodedOp *op) {
    if (!x64_guest_reg_valid(op->rd)) {
        e->failed = 1;
        return;
    }
    const unsigned val_reg = x64_read_guest_reg(e, op->rd, X64_RSI);

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = X64_STUB_PUSH;
    stub.op_ip = op->ip;
    stub.ops_to_add = e->pending_ops + 1u;
    stub.val_reg = (uint8_t)val_reg;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    x64_emit_mov_r32_m32(e, X64_RDI, X64_RBX, (int32_t)offsetof(VCPU, dsp));
    x64_emit_sub_r32_imm32(e, X64_RDI, 1);
    x64_emit_cmp_r32_imm32(e, X64_RDI, (int32_t)DATA_STACK_SIZE);
    const size_t ovf_br = x64_emit_jcc_rel32(e, X64_CC_NC);
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, ovf_br, stub_idx);

    x64_emit_mov_r32_r32(e, X64_RAX, X64_RDI);
    x64_emit_shift_r32_imm8(e, 4u, X64_RAX, 2u);
    x64_emit_mov_r32_m32(e, X64_R8, X64_RBX,
                         (int32_t)offsetof(VCPU, data_stack_base));
    x64_emit_add_r32_r32(e, X64_R8, X64_RAX);

    x64_emit_fast_tlb_probe(e, 3u, 1, stub_idx);

    x64_emit_mov_sib32_r32(e, X64_RAX, X64_R8, val_reg);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, dsp), X64_RDI);
    if (!e->failed) {
        e->stubs[stub_idx].resume_offset = e->count;
    }
}

static void x64_emit_pop_op(X64Emitter *e, const VM_DecodedOp *op) {
    if (!x64_guest_reg_valid(op->rd)) {
        e->failed = 1;
        return;
    }
    const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);

    X64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = X64_STUB_POP;
    stub.op_ip = op->ip;
    stub.ops_to_add = e->pending_ops + 1u;
    stub.rd = op->rd;
    const uint32_t stub_idx = x64_add_stub(e, &stub);

    x64_emit_mov_r32_m32(e, X64_RSI, X64_RBX, (int32_t)offsetof(VCPU, dsp));
    x64_emit_cmp_r32_imm32(e, X64_RSI, (int32_t)DATA_STACK_SIZE);
    const size_t udf_br = x64_emit_jcc_rel32(e, X64_CC_NC);
    x64_add_fixup(e, X64_FIXUP_TARGET_STUB, udf_br, stub_idx);

    x64_emit_mov_r32_r32(e, X64_RAX, X64_RSI);
    x64_emit_shift_r32_imm8(e, 4u, X64_RAX, 2u);
    x64_emit_mov_r32_m32(e, X64_R8, X64_RBX,
                         (int32_t)offsetof(VCPU, data_stack_base));
    x64_emit_add_r32_r32(e, X64_R8, X64_RAX);

    x64_emit_fast_tlb_probe(e, 3u, 0, stub_idx);

    x64_emit_mov_r32_sib32(e, dst, X64_RAX, X64_R8, 0);
    x64_emit_add_r32_imm32(e, X64_RSI, 1);
    x64_emit_mov_m32_r32(e, X64_RBX, (int32_t)offsetof(VCPU, dsp), X64_RSI);
    x64_commit_guest_reg(e, op->rd, dst);
    if (!e->failed) {
        e->stubs[stub_idx].resume_offset = e->count;
    }
    x64_emit_logic_flags(e, dst);
}

void x64_emit_one(X64Emitter *e, const VM_DecodedOp *op) {
    unsigned res_reg = X64_RDI;
    const int alu_mode = x64_emit_alu_body(e, op, !e->omit_flags, &res_reg);
    if (alu_mode != 0) {
        if (!e->omit_flags) {
            x64_emit_materialize_flags(e, alu_mode, res_reg);
        }
        e->pending_ops++;
        return;
    }

    switch (op->op) {
        case OP_DIV:
        case OP_MOD: {
            if (!x64_guest_reg_valid(op->rd) ||
                !x64_guest_reg_valid(op->rs1) ||
                !x64_guest_reg_valid(op->rs2)) {
                e->failed = 1;
                return;
            }
            const unsigned rhs = x64_read_guest_reg(e, op->rs2, X64_RCX);
            x64_emit_mov_r32_r32(e, X64_RCX, rhs);

            X64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = X64_STUB_DIV0;
            stub.op_ip = op->ip;
            stub.ops_to_add = e->pending_ops + 1u;
            const uint32_t stub_idx = x64_add_stub(e, &stub);

            x64_emit_test_r32_r32(e, X64_RCX, X64_RCX);
            const size_t div0_br = x64_emit_jcc_rel32(e, X64_CC_Z);
            x64_add_fixup(e, X64_FIXUP_TARGET_STUB, div0_br, stub_idx);

            const unsigned lhs = x64_read_guest_reg(e, op->rs1, X64_RAX);
            x64_emit_mov_r32_r32(e, X64_RAX, lhs);
            x64_emit_xor_r32_r32(e, X64_RDX, X64_RDX);
            x64_emit_div_r32(e, X64_RCX);

            const unsigned dst = x64_dest_host_reg(e, op->rd, X64_RDI);
            x64_emit_mov_r32_r32(e, dst,
                                 (op->op == OP_DIV) ? X64_RAX : X64_RDX);
            x64_commit_guest_reg(e, op->rd, dst);
            x64_emit_logic_flags(e, dst);
            e->pending_ops++;
            return;
        }
        case OP_LOAD:
            x64_emit_load(e, op, X64_STUB_LOAD8, 0u, 0);
            e->pending_ops++;
            return;
        case OP_LOAD16:
            x64_emit_load(e, op, X64_STUB_LOAD16, 1u, 0);
            e->pending_ops++;
            return;
        case OP_LOAD32:
            x64_emit_load(e, op, X64_STUB_LOAD32, 3u, 0);
            e->pending_ops++;
            return;
        case OP_LOADS8:
            x64_emit_load(e, op, X64_STUB_LOADS8, 0u, 0);
            e->pending_ops++;
            return;
        case OP_LOADS16:
            x64_emit_load(e, op, X64_STUB_LOADS16, 1u, 0);
            e->pending_ops++;
            return;
        case OP_LOADX:
            x64_emit_load(e, op, X64_STUB_LOAD8, 0u, 1);
            e->pending_ops++;
            return;
        case OP_LOADX16:
            x64_emit_load(e, op, X64_STUB_LOAD16, 1u, 1);
            e->pending_ops++;
            return;
        case OP_LOADX32:
            x64_emit_load(e, op, X64_STUB_LOAD32, 3u, 1);
            e->pending_ops++;
            return;
        case OP_STORE:
            x64_emit_store(e, op, X64_STUB_STORE8, 0u, 0);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_STORE16:
            x64_emit_store(e, op, X64_STUB_STORE16, 1u, 0);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_STORE32:
            x64_emit_store(e, op, X64_STUB_STORE32, 3u, 0);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_STOREX:
            x64_emit_store(e, op, X64_STUB_STORE8, 0u, 1);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_STOREX16:
            x64_emit_store(e, op, X64_STUB_STORE16, 1u, 1);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_STOREX32:
            x64_emit_store(e, op, X64_STUB_STORE32, 3u, 1);
            if (e->use_inline_fast_mem) {
                e->pending_ops++;
            }
            return;
        case OP_CALL:
        case OP_RCALL:
        case OP_CALLR:
            x64_emit_call_op(e, op);
            return;
        case OP_RET:
            x64_emit_ret_op(e, op);
            return;
        case OP_PUSH:
            x64_emit_push_op(e, op);
            e->pending_ops++;
            return;
        case OP_POP:
            x64_emit_pop_op(e, op);
            e->pending_ops++;
            return;
        case OP_FENCE:
            x64_emit_mfence(e);
            e->pending_ops++;
            return;
        case OP_PAUSE:
            x64_emit_pause(e);
            e->pending_ops++;
            return;
        default:
            e->failed = 1;
            return;
    }
}

void x64_emit_cold_stubs(X64Emitter *e) {
    for (size_t i = 0u; i < e->stub_count && !e->failed; i++) {
        const X64ColdStub *stub = &e->stubs[i];
        e->stub_offsets[i] = e->count;

        switch (stub->kind) {
            case X64_STUB_LOAD8:
            case X64_STUB_LOAD16:
            case X64_STUB_LOAD32:
            case X64_STUB_LOADS8:
            case X64_STUB_LOADS16: {
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r32_r32(e, X64_RDX, X64_R8);
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                if (stub->kind == X64_STUB_LOAD8 ||
                    stub->kind == X64_STUB_LOADS8) {
                    VmJitRead8Fn helper = e->memory->read8;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                } else if (stub->kind == X64_STUB_LOAD16 ||
                           stub->kind == X64_STUB_LOADS16) {
                    VmJitRead16Fn helper = e->memory->read16
                        ? e->memory->read16 : vm_jit_mem_read16;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                } else {
                    VmJitRead32Fn helper = e->memory->read32;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                }
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_mov_r32_m32(e, X64_RCX, X64_R12,
                                     (int32_t)offsetof(VM, stop_flags));
                x64_emit_test_r32_r32(e, X64_RCX, X64_RCX);
                const size_t ok_br = x64_emit_jcc_rel32(e, X64_CC_Z);
                if (stub->ops_to_add != 0u) {
                    x64_emit_add_r32_imm32(e, X64_R13,
                                           (int32_t)stub->ops_to_add);
                }
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);

                x64_patch_rel32_to(e, ok_br, e->count);
                x64_emit_reload_caller_saved_cached_regs(e);
                const unsigned dst = x64_dest_host_reg(e, stub->rd, X64_RDI);
                if (stub->kind == X64_STUB_LOADS8) {
                    x64_emit_movsx_r32_r8(e, dst, X64_RAX);
                } else if (stub->kind == X64_STUB_LOADS16) {
                    x64_emit_movsx_r32_r16(e, dst, X64_RAX);
                } else {
                    x64_emit_mov_r32_r32(e, dst, X64_RAX);
                }
                x64_commit_guest_reg(e, stub->rd, dst);
                x64_emit_jmp_to(e, stub->resume_offset);
                break;
            }

            case X64_STUB_STORE8:
            case X64_STUB_STORE16:
            case X64_STUB_STORE32: {
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r32_r32(e, X64_RDX, X64_R8);
                x64_emit_mov_r32_r32(e, X64_RCX, stub->val_reg);
                x64_emit_mov_r32_imm32(e, X64_R8, e->code_page_pa);
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                if (stub->kind == X64_STUB_STORE8) {
                    VmJitWrite8Fn helper = e->memory->write8;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                } else if (stub->kind == X64_STUB_STORE16) {
                    VmJitWrite16Fn helper = e->memory->write16
                        ? e->memory->write16 : vm_jit_mem_write16;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                } else {
                    VmJitWrite32Fn helper = e->memory->write32;
                    x64_emit_function_address(e, X64_RAX,
                                              &helper, sizeof(helper));
                }
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_test_r32_r32(e, X64_RAX, X64_RAX);
                const size_t exit_needed = x64_emit_jcc_rel32(e, X64_CC_NZ);
                x64_emit_reload_caller_saved_cached_regs(e);
                x64_emit_jmp_to(e, stub->resume_offset);

                x64_patch_rel32_to(e, exit_needed, e->count);
                if (stub->ops_to_add != 0u) {
                    x64_emit_add_r32_imm32(e, X64_R13,
                                           (int32_t)stub->ops_to_add);
                }
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                break;
            }

            case X64_STUB_CALL:
            case X64_STUB_CALLR: {
                typedef uint32_t (*CallHelperFn)(VM *, VCPU *, uint32_t,
                                                 uint32_t, uint32_t);
                CallHelperFn helper = vm_jit_helper_call;
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                if (stub->kind == X64_STUB_CALLR) {
                    x64_emit_mov_r32_r32(e, X64_RCX, X64_RSI);
                } else {
                    x64_emit_mov_r32_imm32(e, X64_RCX, stub->target_ip);
                }
                x64_emit_mov_r32_imm32(
                    e, X64_RDX, stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r32_imm32(e, X64_R8, e->code_page_pa);
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                x64_emit_function_address(e, X64_RAX,
                                          &helper, sizeof(helper));
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_test_r32_r32(e, X64_RAX, X64_RAX);
                const size_t exit_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                x64_emit_mov_r32_m32(e, X64_RAX, X64_RBX,
                                     (int32_t)offsetof(VCPU, ip));
                x64_emit_chain_reg_no_flush(e, X64_RAX, stub->op_ip);
                break;
            }

            case X64_STUB_RET: {
                typedef uint32_t (*RetHelperFn)(VM *, VCPU *);
                RetHelperFn helper = vm_jit_helper_ret;
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                x64_emit_function_address(e, X64_RAX,
                                          &helper, sizeof(helper));
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_test_r32_r32(e, X64_RAX, X64_RAX);
                const size_t exit_br = x64_emit_jcc_rel32(e, X64_CC_NZ);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                x64_emit_mov_r32_m32(e, X64_RAX, X64_RBX,
                                     (int32_t)offsetof(VCPU, ip));
                x64_emit_chain_reg_no_flush(e, X64_RAX, stub->op_ip);
                break;
            }

            case X64_STUB_PUSH: {
                typedef uint32_t (*PushHelperFn)(VM *, VCPU *, uint32_t,
                                                 uint32_t);
                PushHelperFn helper = vm_jit_helper_push;
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r32_r32(e, X64_RDX, stub->val_reg);
                x64_emit_mov_r32_imm32(e, X64_RCX, e->code_page_pa);
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                x64_emit_function_address(e, X64_RAX,
                                          &helper, sizeof(helper));
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_test_r32_r32(e, X64_RAX, X64_RAX);
                const size_t exit_needed = x64_emit_jcc_rel32(e, X64_CC_NZ);
                x64_emit_reload_caller_saved_cached_regs(e);
                x64_emit_jmp_to(e, stub->resume_offset);

                x64_patch_rel32_to(e, exit_needed, e->count);
                if (stub->ops_to_add != 0u) {
                    x64_emit_add_r32_imm32(e, X64_R13,
                                           (int32_t)stub->ops_to_add);
                }
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                break;
            }

            case X64_STUB_POP: {
                typedef uint64_t (*PopHelperFn)(VM *, VCPU *);
                PopHelperFn helper = vm_jit_helper_pop;
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                x64_emit_function_address(e, X64_RAX,
                                          &helper, sizeof(helper));
                x64_emit_call_r64(e, X64_RAX);
                x64_emit_mov_r64_r64(e, X64_RCX, X64_RAX);
                x64_emit_shr_r64_imm8(e, X64_RCX, 32u);
                x64_emit_test_r32_r32(e, X64_RCX, X64_RCX);
                const size_t ok_br = x64_emit_jcc_rel32(e, X64_CC_Z);
                if (stub->ops_to_add != 0u) {
                    x64_emit_add_r32_imm32(e, X64_R13,
                                           (int32_t)stub->ops_to_add);
                }
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);

                x64_patch_rel32_to(e, ok_br, e->count);
                x64_emit_reload_caller_saved_cached_regs(e);
                const unsigned dst = x64_dest_host_reg(e, stub->rd, X64_RDI);
                x64_emit_mov_r32_r32(e, dst, X64_RAX);
                x64_commit_guest_reg(e, stub->rd, dst);
                x64_emit_jmp_to(e, stub->resume_offset);
                break;
            }

            case X64_STUB_DIV0: {
                typedef void (*Div0HelperFn)(VM *, VCPU *);
                Div0HelperFn helper = vm_jit_helper_div0;
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(
                    e, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                x64_emit_mov_r64_r64(e, X64_RDI, X64_R12);
                x64_emit_mov_r64_r64(e, X64_RSI, X64_RBX);
                x64_emit_function_address(e, X64_RAX,
                                          &helper, sizeof(helper));
                x64_emit_call_r64(e, X64_RAX);
                if (stub->ops_to_add != 0u) {
                    x64_emit_add_r32_imm32(e, X64_R13,
                                           (int32_t)stub->ops_to_add);
                }
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                break;
            }

            case X64_STUB_COND_EXT_EXIT: {
                if (stub->flags_mode != 0u) {
                    x64_emit_materialize_flags(e, (int)stub->flags_mode,
                                               stub->flags_res_reg);
                }
                x64_emit_chain_const(e, stub->target_ip, stub->op_ip);
                break;
            }

            case X64_STUB_BACKEDGE_EXIT: {
                x64_emit_flush_dirty_regs(e);
                x64_emit_guest_position_raw(e, stub->op_ip, stub->target_ip);
                const size_t exit_br = x64_emit_jmp_rel32(e);
                x64_add_fixup(e, X64_FIXUP_TARGET_EXIT, exit_br, 0u);
                break;
            }

            default:
                e->failed = 1;
                return;
        }
    }
}

#endif /* __x86_64__ */
