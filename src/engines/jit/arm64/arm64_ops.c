#include "arm64_internal.h"

#if defined(__aarch64__)

static void a64_emit_addr_reg_imm(A64Emitter *emitter,
                                  unsigned base_guest_reg,
                                  int32_t immediate,
                                  unsigned out_reg) {
    const unsigned base = a64_read_guest_reg(emitter, base_guest_reg, A64_X8);
    if (immediate == 0) {
        a64_emit_mov_w(emitter, out_reg, base);
    } else if (immediate > 0 && (uint32_t)immediate <= 0xFFFu) {
        a64_emit_add_w_imm(emitter, out_reg, base, (uint32_t)immediate);
    } else if (immediate < 0 && immediate != INT32_MIN &&
               (uint32_t)(-immediate) <= 0xFFFu) {
        a64_emit_sub_w_imm(emitter, out_reg, base, (uint32_t)(-immediate));
    } else {
        a64_emit_mov_w_imm(emitter, A64_X9, (uint32_t)immediate);
        a64_emit_add_w(emitter, out_reg, base, A64_X9);
    }
}

static void a64_emit_addr_indexed(A64Emitter *emitter,
                                  unsigned base_guest_reg,
                                  unsigned idx_guest_reg,
                                  int32_t immediate,
                                  unsigned out_reg) {
    const unsigned base = a64_read_guest_reg(emitter, base_guest_reg, A64_X8);
    const unsigned idx = a64_read_guest_reg(emitter, idx_guest_reg, A64_X9);
    a64_emit_add_w(emitter, out_reg, base, idx);
    if (immediate == 0) {
        return;
    }
    if (immediate > 0 && (uint32_t)immediate <= 0xFFFu) {
        a64_emit_add_w_imm(emitter, out_reg, out_reg, (uint32_t)immediate);
    } else if (immediate < 0 && immediate != INT32_MIN &&
               (uint32_t)(-immediate) <= 0xFFFu) {
        a64_emit_sub_w_imm(emitter, out_reg, out_reg, (uint32_t)(-immediate));
    } else {
        a64_emit_mov_w_imm(emitter, A64_X9, (uint32_t)immediate);
        a64_emit_add_w(emitter, out_reg, out_reg, A64_X9);
    }
}

/*
 * Emit an inline fast-TLB load (or direct slow-path call when custom memory
 * hooks are installed).
 * Address is placed in W15.
 */
static void a64_emit_load(A64Emitter *emitter,
                          const VM_DecodedOp *op,
                          A64StubKind stub_kind,
                          unsigned align_mask,
                          int indexed) {
    if (!a64_guest_reg_valid(op->rd) ||
        !a64_guest_reg_valid(op->rs1) ||
        (indexed && !a64_guest_reg_valid(op->rs2))) {
        emitter->failed = 1;
        return;
    }

    if (indexed) {
        a64_emit_addr_indexed(emitter, op->rs1, op->rs2, op->imm, A64_X15);
    } else {
        a64_emit_addr_reg_imm(emitter, op->rs1, op->imm, A64_X15);
    }

    const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);

    if (!emitter->use_inline_fast_mem) {
        a64_emit_flush_dirty_regs(emitter);
        a64_emit_guest_position(emitter, op);
        a64_emit_mov_w(emitter, A64_X2, A64_X15);
        a64_emit_prepare_call(emitter);
        if (stub_kind == A64_STUB_LOAD8 || stub_kind == A64_STUB_LOADS8) {
            VmJitRead8Fn helper = emitter->memory->read8;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        } else if (stub_kind == A64_STUB_LOAD16 ||
                   stub_kind == A64_STUB_LOADS16) {
            VmJitRead16Fn helper = emitter->memory->read16
                ? emitter->memory->read16 : vm_jit_mem_read16;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        } else {
            VmJitRead32Fn helper = emitter->memory->read32;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        }
        a64_emit_blr(emitter, A64_X16);
        if (stub_kind == A64_STUB_LOADS8) {
            a64_emit_sxtb_w(emitter, dst, A64_X0);
        } else if (stub_kind == A64_STUB_LOADS16) {
            a64_emit_sxth_w(emitter, dst, A64_X0);
        } else {
            a64_emit_mov_w(emitter, dst, A64_X0);
        }
        a64_commit_guest_reg(emitter, op->rd, dst);
        a64_emit_logic_flags(emitter, dst);
        return;
    }

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = stub_kind;
    stub.op_ip = op->ip;
    stub.ops_to_add = emitter->pending_ops + 1u;
    stub.rd = op->rd;
    stub.addr_reg = A64_X15;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    if (align_mask != 0u) {
        a64_emit_tst_w_imm(emitter, A64_X15, align_mask);
        const size_t align_miss = emitter->count;
        a64_emit(emitter, 0u);
        a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                      align_miss, stub_idx, 0u, 0u, A64_COND_NE);
    }

    a64_emit_ubfx_w(emitter, A64_X8, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X9, A64_X22, A64_X8, 4u);
    a64_emit_ldr_w(emitter, A64_X10, A64_X9, VM_JIT_CTX_FAST_TLB_OFFSET);
    a64_emit_cmp_w_lsr(emitter, A64_X10, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_miss = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_miss, stub_idx, 0u, 0u, A64_COND_NE);
    a64_emit_ldr_x(emitter, A64_X10, A64_X9, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);

    switch (stub_kind) {
        case A64_STUB_LOAD8:
            a64_emit_ldrb_uxtw(emitter, dst, A64_X10, A64_X15);
            break;
        case A64_STUB_LOADS8:
            a64_emit_ldrsb_uxtw(emitter, dst, A64_X10, A64_X15);
            break;
        case A64_STUB_LOAD16:
            a64_emit_ldrh_uxtw(emitter, dst, A64_X10, A64_X15);
            break;
        case A64_STUB_LOADS16:
            a64_emit_ldrsh_uxtw(emitter, dst, A64_X10, A64_X15);
            break;
        case A64_STUB_LOAD32:
            a64_emit_ldr_w_uxtw(emitter, dst, A64_X10, A64_X15);
            break;
        default:
            emitter->failed = 1;
            return;
    }
    a64_commit_guest_reg(emitter, op->rd, dst);
    if (!emitter->failed) {
        emitter->stubs[stub_idx].resume_word = emitter->count;
    }
    a64_emit_logic_flags(emitter, dst);
}

static void a64_emit_store(A64Emitter *emitter,
                           const VM_DecodedOp *op,
                           A64StubKind stub_kind,
                           unsigned align_mask,
                           int indexed) {
    if (!a64_guest_reg_valid(op->rd) ||
        !a64_guest_reg_valid(op->rs1) ||
        (indexed && !a64_guest_reg_valid(op->rs2))) {
        emitter->failed = 1;
        return;
    }

    if (indexed) {
        a64_emit_addr_indexed(emitter, op->rs1, op->rs2, op->imm, A64_X15);
    } else {
        a64_emit_addr_reg_imm(emitter, op->rs1, op->imm, A64_X15);
    }
    const unsigned val_reg = a64_read_guest_reg(emitter, op->rd, A64_X14);

    if (!emitter->use_inline_fast_mem) {
        a64_emit_flush_dirty_regs(emitter);
        a64_emit_guest_position(emitter, op);
        a64_emit_mov_w(emitter, A64_X2, A64_X15);
        a64_emit_mov_w(emitter, A64_X3, val_reg);
        a64_emit_mov_w_imm(emitter, A64_X4, emitter->code_page_pa);
        a64_emit_prepare_call(emitter);
        if (stub_kind == A64_STUB_STORE8) {
            VmJitWrite8Fn helper = emitter->memory->write8;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        } else if (stub_kind == A64_STUB_STORE16) {
            VmJitWrite16Fn helper = emitter->memory->write16
                ? emitter->memory->write16 : vm_jit_mem_write16;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        } else {
            VmJitWrite32Fn helper = emitter->memory->write32;
            a64_emit_function_address(emitter, A64_X16,
                                      &helper, sizeof(helper));
        }
        a64_emit_blr(emitter, A64_X16);
        emitter->pending_ops++;
        a64_emit_flush_pending_ops(emitter);
        const size_t exit_br = emitter->count;
        a64_emit(emitter, 0u);
        a64_add_fixup(emitter, A64_FIXUP_CBNZ, A64_FIXUP_TARGET_EXIT,
                      exit_br, 0u, A64_X0, 0u, 0u);
        return;
    }

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = stub_kind;
    stub.op_ip = op->ip;
    stub.ops_to_add = emitter->pending_ops + 1u;
    stub.addr_reg = A64_X15;
    stub.val_reg = (uint8_t)val_reg;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    if (align_mask != 0u) {
        a64_emit_tst_w_imm(emitter, A64_X15, align_mask);
        const size_t align_miss = emitter->count;
        a64_emit(emitter, 0u);
        a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                      align_miss, stub_idx, 0u, 0u, A64_COND_NE);
    }

    a64_emit_ubfx_w(emitter, A64_X8, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X9, A64_X22, A64_X8, 4u);
    a64_emit_ldr_w(emitter, A64_X10, A64_X9, VM_JIT_CTX_FAST_TLB_OFFSET + 4u);
    a64_emit_cmp_w_lsr(emitter, A64_X10, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_miss = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_miss, stub_idx, 0u, 0u, A64_COND_NE);
    a64_emit_ldr_x(emitter, A64_X10, A64_X9, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);

    switch (stub_kind) {
        case A64_STUB_STORE8:
            a64_emit_strb_uxtw(emitter, val_reg, A64_X10, A64_X15);
            break;
        case A64_STUB_STORE16:
            a64_emit_strh_uxtw(emitter, val_reg, A64_X10, A64_X15);
            break;
        case A64_STUB_STORE32:
            a64_emit_str_w_uxtw(emitter, val_reg, A64_X10, A64_X15);
            break;
        default:
            emitter->failed = 1;
            return;
    }
    if (!emitter->failed) {
        emitter->stubs[stub_idx].resume_word = emitter->count;
    }
}

/*
 * Emit a pure ALU/move/shift/mul/cpuid op's core computation WITHOUT updating
 * cpu->flags. Returns:
 *   flags_mode: 1=add (NZCV set by ADDS), 2=sub (NZCV set by SUBS),
 *               3=logic (result written to *res_reg_out), 0=not pure ALU.
 */
static int a64_emit_alu_body(A64Emitter *emitter,
                             const VM_DecodedOp *op,
                             int set_nzcv,
                             unsigned *res_reg_out) {
    switch (op->op) {
        case OP_MOVI: {
            if (!a64_guest_reg_valid(op->rd)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            a64_emit_mov_w_imm(emitter, dst, (uint32_t)op->imm);
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_MOV: {
            if (!a64_guest_reg_valid(op->rd) || !a64_guest_reg_valid(op->rs1)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned src = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            a64_emit_mov_w(emitter, dst, src);
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_ADD:
        case OP_SUB:
        case OP_MUL: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1) ||
                !a64_guest_reg_valid(op->rs2)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned rhs = a64_read_guest_reg(emitter, op->rs2, A64_X9);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            if (op->op == OP_ADD) {
                if (set_nzcv) {
                    a64_emit_adds_w(emitter, dst, lhs, rhs);
                } else {
                    a64_emit_add_w(emitter, dst, lhs, rhs);
                }
                a64_commit_guest_reg(emitter, op->rd, dst);
                *res_reg_out = dst;
                return 1;
            }
            if (op->op == OP_SUB) {
                if (set_nzcv) {
                    a64_emit_subs_w(emitter, dst, lhs, rhs);
                } else {
                    a64_emit_sub_w(emitter, dst, lhs, rhs);
                }
                a64_commit_guest_reg(emitter, op->rd, dst);
                *res_reg_out = dst;
                return 2;
            }
            a64_emit_mul_w(emitter, dst, lhs, rhs);
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_INC:
        case OP_ADDI:
        case OP_SUBI: {
            if (!a64_guest_reg_valid(op->rd) ||
                (op->op != OP_INC && !a64_guest_reg_valid(op->rs1))) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned src_guest = (op->op == OP_INC) ? op->rd : op->rs1;
            const unsigned lhs = a64_read_guest_reg(emitter, src_guest, A64_X8);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            const uint32_t imm = (op->op == OP_INC) ? 1u : (uint32_t)op->imm;
            if (op->op == OP_SUBI) {
                if (imm <= 0xFFFu) {
                    if (set_nzcv) {
                        a64_emit_subs_w_imm(emitter, dst, lhs, imm);
                    } else {
                        a64_emit_sub_w_imm(emitter, dst, lhs, imm);
                    }
                } else {
                    a64_emit_mov_w_imm(emitter, A64_X9, imm);
                    if (set_nzcv) {
                        a64_emit_subs_w(emitter, dst, lhs, A64_X9);
                    } else {
                        a64_emit_sub_w(emitter, dst, lhs, A64_X9);
                    }
                }
                a64_commit_guest_reg(emitter, op->rd, dst);
                *res_reg_out = dst;
                return 2;
            }
            if (imm <= 0xFFFu) {
                if (set_nzcv) {
                    a64_emit_adds_w_imm(emitter, dst, lhs, imm);
                } else {
                    a64_emit_add_w_imm(emitter, dst, lhs, imm);
                }
            } else {
                a64_emit_mov_w_imm(emitter, A64_X9, imm);
                if (set_nzcv) {
                    a64_emit_adds_w(emitter, dst, lhs, A64_X9);
                } else {
                    a64_emit_add_w(emitter, dst, lhs, A64_X9);
                }
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 1;
        }
        case OP_CMP:
        case OP_CMPI: {
            if (!a64_guest_reg_valid(op->rd) ||
                (op->op == OP_CMP && !a64_guest_reg_valid(op->rs1))) {
                emitter->failed = 1;
                return 0;
            }
            if (!set_nzcv) {
                *res_reg_out = A64_X10;
                return 2;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rd, A64_X8);
            if (op->op == OP_CMP) {
                const unsigned rhs =
                    a64_read_guest_reg(emitter, op->rs1, A64_X9);
                a64_emit_subs_w(emitter, A64_WZR, lhs, rhs);
            } else {
                const uint32_t imm = (uint32_t)op->imm;
                if (imm <= 0xFFFu) {
                    a64_emit_cmp_w_imm(emitter, lhs, imm);
                } else {
                    a64_emit_mov_w_imm(emitter, A64_X9, imm);
                    a64_emit_subs_w(emitter, A64_WZR, lhs, A64_X9);
                }
            }
            *res_reg_out = A64_X10;
            return 2;
        }
        case OP_AND:
        case OP_OR:
        case OP_XOR: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1) ||
                !a64_guest_reg_valid(op->rs2)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned rhs = a64_read_guest_reg(emitter, op->rs2, A64_X9);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            if (op->op == OP_AND) {
                a64_emit_and_w(emitter, dst, lhs, rhs);
            } else if (op->op == OP_OR) {
                a64_emit_orr_w(emitter, dst, lhs, rhs);
            } else {
                a64_emit_eor_w(emitter, dst, lhs, rhs);
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_ANDI:
        case OP_ORI:
        case OP_XORI: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            if (op->op == OP_ANDI) {
                a64_emit_and_w_imm(emitter, dst, lhs, (uint32_t)op->imm);
            } else if (op->op == OP_ORI) {
                a64_emit_orr_w_imm(emitter, dst, lhs, (uint32_t)op->imm);
            } else {
                a64_emit_eor_w_imm(emitter, dst, lhs, (uint32_t)op->imm);
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_NOT: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            a64_emit_mvn_w(emitter, dst, lhs);
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_SHL:
        case OP_SHR:
        case OP_SAR:
        case OP_ROL:
        case OP_ROR: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1) ||
                !a64_guest_reg_valid(op->rs2)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned rhs = a64_read_guest_reg(emitter, op->rs2, A64_X9);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            switch (op->op) {
                case OP_SHL:
                    a64_emit_lslv_w(emitter, dst, lhs, rhs);
                    break;
                case OP_SHR:
                    a64_emit_lsrv_w(emitter, dst, lhs, rhs);
                    break;
                case OP_SAR:
                    a64_emit_asrv_w(emitter, dst, lhs, rhs);
                    break;
                case OP_ROL:
                    a64_emit_neg_w(emitter, A64_X9, rhs);
                    a64_emit_rorv_w(emitter, dst, lhs, A64_X9);
                    break;
                case OP_ROR:
                    a64_emit_rorv_w(emitter, dst, lhs, rhs);
                    break;
                default:
                    emitter->failed = 1;
                    return 0;
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_SHLI:
        case OP_SHRI:
        case OP_ROLI:
        case OP_RORI: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            const unsigned sh = (uint32_t)op->imm & 31u;
            if (op->op == OP_SHLI) {
                a64_emit_lsl_w(emitter, dst, lhs, sh);
            } else if (op->op == OP_SHRI) {
                a64_emit_lsr_w(emitter, dst, lhs, sh);
            } else if (op->op == OP_ROLI) {
                a64_emit_ror_w_imm(emitter, dst, lhs, (32u - sh) & 31u);
            } else {
                a64_emit_ror_w_imm(emitter, dst, lhs, sh);
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        case OP_CPUID: {
            if (!a64_guest_reg_valid(op->rd)) {
                emitter->failed = 1;
                return 0;
            }
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);
            a64_emit_ldr_w(emitter, dst, A64_X20, offsetof(VCPU, core_id));
            a64_commit_guest_reg(emitter, op->rd, dst);
            *res_reg_out = dst;
            return 3;
        }
        default:
            return 0;
    }
}

static void a64_emit_materialize_flags(A64Emitter *emitter,
                                       int flags_mode,
                                       unsigned res_reg) {
    const int saved = emitter->omit_flags;
    emitter->omit_flags = 0;
    if (flags_mode == 1) {
        a64_emit_arithmetic_flags(emitter, 0);
    } else if (flags_mode == 2) {
        a64_emit_arithmetic_flags(emitter, 1);
    } else if (flags_mode == 3) {
        a64_emit_logic_flags(emitter, res_reg);
    }
    emitter->omit_flags = saved;
}

static int a64_can_fuse_pair(uint8_t prod_op, uint8_t br_op) {
    if (!a64_is_conditional_branch(br_op)) {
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

int a64_try_emit_fused(A64Emitter *emitter,
                       const VmJitBlock *block,
                       uint32_t index,
                       const size_t *op_words,
                       const uint8_t *flags_live_in) {
    if (index + 1u >= block->count) {
        return 0;
    }
    const VM_DecodedOp *prod = &block->ops[index];
    const VM_DecodedOp *br = &block->ops[index + 1u];
    if (!a64_can_fuse_pair(prod->op, br->op)) {
        return 0;
    }

    vm_addr_t target_ip = 0u;
    uint32_t target_index = 0u;
    if (!a64_direct_branch_target(br, &target_ip)) {
        return 0;
    }
    const int target_in_block =
        a64_find_block_target(block, target_ip, &target_index);

    unsigned res_reg = A64_X10;
    const int flags_mode = a64_emit_alu_body(emitter, prod, 1, &res_reg);
    if (flags_mode == 0 || emitter->failed) {
        return 0;
    }

    /* Flush batched instruction counter for producer + branch (ADD preserves NZCV). */
    emitter->pending_ops += 2u;
    a64_emit_flush_pending_ops(emitter);

    const int is_logic = (flags_mode == 3);
    const int subtract = (flags_mode == 2);
    const unsigned cond = is_logic ? 0u : a64_fused_cond_code(br->op, subtract);
    const int logic_take_zero =
        (br->op == OP_JZ || br->op == OP_RJZ);

    const int live_taken =
        target_in_block ? (flags_live_in[target_index] != 0u) : 1;
    const int live_fallthrough =
        (index + 2u < block->count) ? (flags_live_in[index + 2u] != 0u) : 1;

    /* 1. Intra-block backedge */
    if (target_in_block && target_index <= index) {
        if (live_taken) {
            a64_emit_materialize_flags(emitter, flags_mode, res_reg);
        }
        /* Skip backedge when guest condition is FALSE */
        const size_t skip_br = emitter->count;
        a64_emit(emitter, 0u);

        /* Taken backedge: check loop budget and branch straight to loop head! */
        a64_emit_cmp_w_imm(emitter, A64_X21, VM_JIT_NATIVE_LOOP_BUDGET);
        const size_t loop_br = emitter->count;
        a64_emit(emitter, 0u);
        a64_patch_cond_branch_to(emitter, loop_br,
                                 op_words[target_index], A64_COND_CC);

        /* Budget reached -> jump to cold backedge exit stub */
        A64ColdStub stub;
        memset(&stub, 0, sizeof(stub));
        stub.kind = A64_STUB_BACKEDGE_EXIT;
        stub.op_ip = br->ip;
        stub.target_ip = target_ip;
        const uint32_t stub_idx = a64_add_stub(emitter, &stub);
        const size_t budget_br = emitter->count;
        a64_emit(emitter, 0u);
        a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_STUB,
                      budget_br, stub_idx, 0u, 0u, 0u);

        const size_t fallthrough_word = emitter->count;
        if (is_logic) {
            a64_patch_cbz_to(emitter, skip_br, fallthrough_word, res_reg,
                             logic_take_zero ? 1 : 0, 0);
        } else {
            a64_patch_cond_branch_to(emitter, skip_br, fallthrough_word,
                                     cond ^ 1u);
        }
        if (!live_taken && live_fallthrough) {
            a64_emit_materialize_flags(emitter, flags_mode, res_reg);
        }
        return 1;
    }

    /* 2. Intra-block forward branch */
    if (target_in_block) {
        if (live_taken) {
            a64_emit_materialize_flags(emitter, flags_mode, res_reg);
        }
        const size_t fwd_br = emitter->count;
        a64_emit(emitter, 0u);
        if (is_logic) {
            a64_add_fixup(emitter,
                          logic_take_zero ? A64_FIXUP_CBZ : A64_FIXUP_CBNZ,
                          A64_FIXUP_TARGET_OP, fwd_br, target_index,
                          res_reg, 0u, 0u);
        } else {
            a64_add_fixup(emitter, A64_FIXUP_BCOND,
                          A64_FIXUP_TARGET_OP, fwd_br, target_index,
                          0u, 0u, cond);
        }
        if (!live_taken && live_fallthrough) {
            a64_emit_materialize_flags(emitter, flags_mode, res_reg);
        }
        return 1;
    }

    /* 3. External conditional branch (chains via cold stub!) */
    if (live_fallthrough) {
        a64_emit_materialize_flags(emitter, flags_mode, res_reg);
    }
    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = A64_STUB_COND_EXT_EXIT;
    stub.op_ip = br->ip;
    stub.target_ip = target_ip;
    stub.flags_mode = live_fallthrough ? 0u : (uint8_t)flags_mode;
    stub.flags_res_reg = (uint8_t)res_reg;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    const size_t ext_br = emitter->count;
    a64_emit(emitter, 0u);
    if (is_logic) {
        a64_add_fixup(emitter,
                      logic_take_zero ? A64_FIXUP_CBZ : A64_FIXUP_CBNZ,
                      A64_FIXUP_TARGET_STUB, ext_br, stub_idx,
                      res_reg, 0u, 0u);
    } else {
        a64_add_fixup(emitter, A64_FIXUP_BCOND,
                      A64_FIXUP_TARGET_STUB, ext_br, stub_idx,
                      0u, 0u, cond);
    }
    return 1;
}

static void a64_emit_call_op(A64Emitter *emitter, const VM_DecodedOp *op) {
    const int is_indirect = (op->op == OP_CALLR);
    vm_addr_t target_ip = 0u;
    if (is_indirect) {
        if (!a64_guest_reg_valid(op->rd)) {
            emitter->failed = 1;
            return;
        }
        const unsigned src = a64_read_guest_reg(emitter, op->rd, A64_X14);
        a64_emit_mov_w(emitter, A64_X14, src);
    } else if (op->op == OP_CALL) {
        target_ip = (vm_addr_t)op->imm;
    } else {
        target_ip = a64_relative_target(op);
    }

    emitter->pending_ops++;
    a64_emit_flush_pending_ops(emitter);

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = is_indirect ? A64_STUB_CALLR : A64_STUB_CALL;
    stub.op_ip = op->ip;
    stub.target_ip = target_ip;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    /* Fast path: check csp in [1..CALL_STACK_SIZE] and write via fast_tlb */
    a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, csp));
    a64_emit_sub_w_imm(emitter, A64_X8, A64_X8, 1u);
    a64_emit_cmp_w_imm(emitter, A64_X8, CALL_STACK_SIZE);
    const size_t ovf_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  ovf_br, stub_idx, 0u, 0u, A64_COND_CS);

    a64_emit_ldr_w(emitter, A64_X9, A64_X20, offsetof(VCPU, call_stack_base));
    a64_emit_lsl_w(emitter, A64_X10, A64_X8, 3u);
    a64_emit_add_w(emitter, A64_X15, A64_X9, A64_X10);
    a64_emit_tst_w_imm(emitter, A64_X15, 7u);
    const size_t align_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  align_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ubfx_w(emitter, A64_X10, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X11, A64_X22, A64_X10, 4u);
    a64_emit_ldr_w(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 4u);
    a64_emit_cmp_w_lsr(emitter, A64_X12, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ldr_x(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);
    a64_emit_mov_x_imm(emitter, A64_X10,
                       (uint64_t)(op->ip + (vm_addr_t)sizeof(uint64_t)));
    a64_emit_str_x_uxtw(emitter, A64_X10, A64_X12, A64_X15);
    a64_emit_str_w(emitter, A64_X8, A64_X20, offsetof(VCPU, csp));

    if (is_indirect) {
        a64_emit_chain_reg(emitter, A64_X14, op->ip);
    } else {
        a64_emit_chain_const(emitter, target_ip, op->ip);
    }
}

static void a64_emit_ret_op(A64Emitter *emitter, const VM_DecodedOp *op) {
    emitter->pending_ops++;
    a64_emit_flush_pending_ops(emitter);

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = A64_STUB_RET;
    stub.op_ip = op->ip;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, csp));
    a64_emit_cmp_w_imm(emitter, A64_X8, CALL_STACK_SIZE);
    const size_t udf_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  udf_br, stub_idx, 0u, 0u, A64_COND_CS);

    a64_emit_ldr_w(emitter, A64_X9, A64_X20, offsetof(VCPU, call_stack_base));
    a64_emit_lsl_w(emitter, A64_X10, A64_X8, 3u);
    a64_emit_add_w(emitter, A64_X15, A64_X9, A64_X10);
    a64_emit_tst_w_imm(emitter, A64_X15, 7u);
    const size_t align_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  align_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ubfx_w(emitter, A64_X10, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X11, A64_X22, A64_X10, 4u);
    a64_emit_ldr_w(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET);
    a64_emit_cmp_w_lsr(emitter, A64_X12, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ldr_x(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);
    a64_emit_ldr_w_uxtw(emitter, A64_X14, A64_X12, A64_X15);
    a64_emit_add_w_imm(emitter, A64_X8, A64_X8, 1u);
    a64_emit_str_w(emitter, A64_X8, A64_X20, offsetof(VCPU, csp));

    a64_emit_chain_reg(emitter, A64_X14, op->ip);
}

static void a64_emit_push_op(A64Emitter *emitter, const VM_DecodedOp *op) {
    if (!a64_guest_reg_valid(op->rd)) {
        emitter->failed = 1;
        return;
    }
    const unsigned val_reg = a64_read_guest_reg(emitter, op->rd, A64_X14);

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = A64_STUB_PUSH;
    stub.op_ip = op->ip;
    stub.ops_to_add = emitter->pending_ops + 1u;
    stub.val_reg = (uint8_t)val_reg;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, dsp));
    a64_emit_sub_w_imm(emitter, A64_X8, A64_X8, 1u);
    a64_emit_cmp_w_imm(emitter, A64_X8, DATA_STACK_SIZE);
    const size_t ovf_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  ovf_br, stub_idx, 0u, 0u, A64_COND_CS);

    a64_emit_ldr_w(emitter, A64_X9, A64_X20, offsetof(VCPU, data_stack_base));
    a64_emit_lsl_w(emitter, A64_X10, A64_X8, 2u);
    a64_emit_add_w(emitter, A64_X15, A64_X9, A64_X10);
    a64_emit_tst_w_imm(emitter, A64_X15, 3u);
    const size_t align_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  align_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ubfx_w(emitter, A64_X10, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X11, A64_X22, A64_X10, 4u);
    a64_emit_ldr_w(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 4u);
    a64_emit_cmp_w_lsr(emitter, A64_X12, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ldr_x(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);
    a64_emit_str_w_uxtw(emitter, val_reg, A64_X12, A64_X15);
    a64_emit_str_w(emitter, A64_X8, A64_X20, offsetof(VCPU, dsp));
    if (!emitter->failed) {
        emitter->stubs[stub_idx].resume_word = emitter->count;
    }
}

static void a64_emit_pop_op(A64Emitter *emitter, const VM_DecodedOp *op) {
    if (!a64_guest_reg_valid(op->rd)) {
        emitter->failed = 1;
        return;
    }
    const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);

    A64ColdStub stub;
    memset(&stub, 0, sizeof(stub));
    stub.kind = A64_STUB_POP;
    stub.op_ip = op->ip;
    stub.ops_to_add = emitter->pending_ops + 1u;
    stub.rd = op->rd;
    const uint32_t stub_idx = a64_add_stub(emitter, &stub);

    a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, dsp));
    a64_emit_cmp_w_imm(emitter, A64_X8, DATA_STACK_SIZE);
    const size_t udf_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  udf_br, stub_idx, 0u, 0u, A64_COND_CS);

    a64_emit_ldr_w(emitter, A64_X9, A64_X20, offsetof(VCPU, data_stack_base));
    a64_emit_lsl_w(emitter, A64_X10, A64_X8, 2u);
    a64_emit_add_w(emitter, A64_X15, A64_X9, A64_X10);
    a64_emit_tst_w_imm(emitter, A64_X15, 3u);
    const size_t align_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  align_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ubfx_w(emitter, A64_X10, A64_X15,
                    VM_RAM_PAGE_SHIFT, VM_JIT_FAST_TLB_BITS);
    a64_emit_add_x_lsl(emitter, A64_X11, A64_X22, A64_X10, 4u);
    a64_emit_ldr_w(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET);
    a64_emit_cmp_w_lsr(emitter, A64_X12, A64_X15, VM_RAM_PAGE_SHIFT);
    const size_t tlb_br = emitter->count;
    a64_emit(emitter, 0u);
    a64_add_fixup(emitter, A64_FIXUP_BCOND, A64_FIXUP_TARGET_STUB,
                  tlb_br, stub_idx, 0u, 0u, A64_COND_NE);

    a64_emit_ldr_x(emitter, A64_X12, A64_X11, VM_JIT_CTX_FAST_TLB_OFFSET + 8u);
    a64_emit_ldr_w_uxtw(emitter, dst, A64_X12, A64_X15);
    a64_emit_add_w_imm(emitter, A64_X8, A64_X8, 1u);
    a64_emit_str_w(emitter, A64_X8, A64_X20, offsetof(VCPU, dsp));
    a64_commit_guest_reg(emitter, op->rd, dst);
    if (!emitter->failed) {
        emitter->stubs[stub_idx].resume_word = emitter->count;
    }
    a64_emit_logic_flags(emitter, dst);
}

void a64_emit_one(A64Emitter *emitter, const VM_DecodedOp *op) {
    unsigned res_reg = A64_X10;
    const int alu_mode =
        a64_emit_alu_body(emitter, op, !emitter->omit_flags, &res_reg);
    if (alu_mode != 0) {
        if (!emitter->omit_flags) {
            a64_emit_materialize_flags(emitter, alu_mode, res_reg);
        }
        emitter->pending_ops++;
        return;
    }

    switch (op->op) {
        case OP_DIV:
        case OP_MOD: {
            if (!a64_guest_reg_valid(op->rd) ||
                !a64_guest_reg_valid(op->rs1) ||
                !a64_guest_reg_valid(op->rs2)) {
                emitter->failed = 1;
                return;
            }
            const unsigned lhs = a64_read_guest_reg(emitter, op->rs1, A64_X8);
            const unsigned rhs = a64_read_guest_reg(emitter, op->rs2, A64_X9);
            const unsigned dst = a64_dest_host_reg(emitter, op->rd, A64_X10);

            A64ColdStub stub;
            memset(&stub, 0, sizeof(stub));
            stub.kind = A64_STUB_DIV0;
            stub.op_ip = op->ip;
            stub.ops_to_add = emitter->pending_ops + 1u;
            const uint32_t stub_idx = a64_add_stub(emitter, &stub);

            const size_t div0_br = emitter->count;
            a64_emit(emitter, 0u);
            a64_add_fixup(emitter, A64_FIXUP_CBZ, A64_FIXUP_TARGET_STUB,
                          div0_br, stub_idx, rhs, 0u, 0u);

            if (op->op == OP_DIV) {
                a64_emit_udiv_w(emitter, dst, lhs, rhs);
            } else {
                a64_emit_udiv_w(emitter, A64_X11, lhs, rhs);
                a64_emit_msub_w(emitter, dst, A64_X11, rhs, lhs);
            }
            a64_commit_guest_reg(emitter, op->rd, dst);
            a64_emit_logic_flags(emitter, dst);
            emitter->pending_ops++;
            return;
        }
        case OP_LOAD:
            a64_emit_load(emitter, op, A64_STUB_LOAD8, 0u, 0);
            emitter->pending_ops++;
            return;
        case OP_LOAD16:
            a64_emit_load(emitter, op, A64_STUB_LOAD16, 1u, 0);
            emitter->pending_ops++;
            return;
        case OP_LOAD32:
            a64_emit_load(emitter, op, A64_STUB_LOAD32, 3u, 0);
            emitter->pending_ops++;
            return;
        case OP_LOADS8:
            a64_emit_load(emitter, op, A64_STUB_LOADS8, 0u, 0);
            emitter->pending_ops++;
            return;
        case OP_LOADS16:
            a64_emit_load(emitter, op, A64_STUB_LOADS16, 1u, 0);
            emitter->pending_ops++;
            return;
        case OP_LOADX:
            a64_emit_load(emitter, op, A64_STUB_LOAD8, 0u, 1);
            emitter->pending_ops++;
            return;
        case OP_LOADX16:
            a64_emit_load(emitter, op, A64_STUB_LOAD16, 1u, 1);
            emitter->pending_ops++;
            return;
        case OP_LOADX32:
            a64_emit_load(emitter, op, A64_STUB_LOAD32, 3u, 1);
            emitter->pending_ops++;
            return;
        case OP_STORE:
            a64_emit_store(emitter, op, A64_STUB_STORE8, 0u, 0);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_STORE16:
            a64_emit_store(emitter, op, A64_STUB_STORE16, 1u, 0);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_STORE32:
            a64_emit_store(emitter, op, A64_STUB_STORE32, 3u, 0);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_STOREX:
            a64_emit_store(emitter, op, A64_STUB_STORE8, 0u, 1);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_STOREX16:
            a64_emit_store(emitter, op, A64_STUB_STORE16, 1u, 1);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_STOREX32:
            a64_emit_store(emitter, op, A64_STUB_STORE32, 3u, 1);
            if (emitter->use_inline_fast_mem) {
                emitter->pending_ops++;
            }
            return;
        case OP_CALL:
        case OP_RCALL:
        case OP_CALLR:
            a64_emit_call_op(emitter, op);
            return;
        case OP_RET:
            a64_emit_ret_op(emitter, op);
            return;
        case OP_PUSH:
            a64_emit_push_op(emitter, op);
            emitter->pending_ops++;
            return;
        case OP_POP:
            a64_emit_pop_op(emitter, op);
            emitter->pending_ops++;
            return;
        case OP_FENCE:
            a64_emit(emitter, 0xD5033BBFu); /* dmb ish */
            emitter->pending_ops++;
            return;
        case OP_PAUSE:
            a64_emit(emitter, 0xD503203Fu); /* yield */
            emitter->pending_ops++;
            return;
        default:
            emitter->failed = 1;
            return;
    }
}

void a64_emit_cold_stubs(A64Emitter *emitter) {
    for (size_t i = 0u; i < emitter->stub_count && !emitter->failed; i++) {
        const A64ColdStub *stub = &emitter->stubs[i];
        emitter->stub_words[i] = emitter->count;

        switch (stub->kind) {
            case A64_STUB_LOAD8:
            case A64_STUB_LOAD16:
            case A64_STUB_LOAD32:
            case A64_STUB_LOADS8:
            case A64_STUB_LOADS16: {
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_mov_w(emitter, A64_X2, stub->addr_reg);
                a64_emit_prepare_call(emitter);
                if (stub->kind == A64_STUB_LOAD8 ||
                    stub->kind == A64_STUB_LOADS8) {
                    VmJitRead8Fn helper = emitter->memory->read8;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                } else if (stub->kind == A64_STUB_LOAD16 ||
                           stub->kind == A64_STUB_LOADS16) {
                    VmJitRead16Fn helper = emitter->memory->read16
                        ? emitter->memory->read16 : vm_jit_mem_read16;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                } else {
                    VmJitRead32Fn helper = emitter->memory->read32;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                }
                a64_emit_blr(emitter, A64_X16);
                /* Check if read panicked/stopped the VM */
                a64_emit_ldr_w(emitter, A64_X8, A64_X19,
                               offsetof(VM, stop_flags));
                const size_t ok_br = emitter->count;
                a64_emit(emitter, 0u);
                if (stub->ops_to_add != 0u) {
                    a64_emit_add_w_imm(emitter, A64_X21, A64_X21,
                                       stub->ops_to_add);
                }
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                a64_patch_cbz_to(emitter, ok_br, emitter->count, A64_X8, 0, 0);

                const unsigned dst =
                    a64_dest_host_reg(emitter, stub->rd, A64_X10);
                if (stub->kind == A64_STUB_LOADS8) {
                    a64_emit_sxtb_w(emitter, dst, A64_X0);
                } else if (stub->kind == A64_STUB_LOADS16) {
                    a64_emit_sxth_w(emitter, dst, A64_X0);
                } else {
                    a64_emit_mov_w(emitter, dst, A64_X0);
                }
                a64_commit_guest_reg(emitter, stub->rd, dst);
                a64_emit_b_to(emitter, stub->resume_word);
                break;
            }

            case A64_STUB_STORE8:
            case A64_STUB_STORE16:
            case A64_STUB_STORE32: {
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_mov_w(emitter, A64_X2, stub->addr_reg);
                a64_emit_mov_w(emitter, A64_X3, stub->val_reg);
                a64_emit_mov_w_imm(emitter, A64_X4, emitter->code_page_pa);
                a64_emit_prepare_call(emitter);
                if (stub->kind == A64_STUB_STORE8) {
                    VmJitWrite8Fn helper = emitter->memory->write8;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                } else if (stub->kind == A64_STUB_STORE16) {
                    VmJitWrite16Fn helper = emitter->memory->write16
                        ? emitter->memory->write16 : vm_jit_mem_write16;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                } else {
                    VmJitWrite32Fn helper = emitter->memory->write32;
                    a64_emit_function_address(emitter, A64_X16,
                                              &helper, sizeof(helper));
                }
                a64_emit_blr(emitter, A64_X16);
                const size_t resume_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_patch_cbz_to(emitter, resume_br, stub->resume_word,
                                 A64_X0, 0, 0);
                if (stub->ops_to_add != 0u) {
                    a64_emit_add_w_imm(emitter, A64_X21, A64_X21,
                                       stub->ops_to_add);
                }
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                break;
            }

            case A64_STUB_CALL:
            case A64_STUB_CALLR: {
                typedef uint32_t (*CallHelperFn)(VM *, VCPU *, uint32_t,
                                                 uint32_t, uint32_t);
                CallHelperFn helper = vm_jit_helper_call;
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_mov_w_imm(emitter, A64_X2,
                                   stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                if (stub->kind == A64_STUB_CALLR) {
                    a64_emit_mov_w(emitter, A64_X3, A64_X14);
                } else {
                    a64_emit_mov_w_imm(emitter, A64_X3, stub->target_ip);
                }
                a64_emit_mov_w_imm(emitter, A64_X4, emitter->code_page_pa);
                a64_emit_prepare_call(emitter);
                a64_emit_function_address(emitter, A64_X16,
                                          &helper, sizeof(helper));
                a64_emit_blr(emitter, A64_X16);
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_CBNZ, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, A64_X0, 0u, 0u);
                a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, ip));
                a64_emit_chain_reg(emitter, A64_X8, stub->op_ip);
                break;
            }

            case A64_STUB_RET: {
                typedef uint32_t (*RetHelperFn)(VM *, VCPU *);
                RetHelperFn helper = vm_jit_helper_ret;
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_prepare_call(emitter);
                a64_emit_function_address(emitter, A64_X16,
                                          &helper, sizeof(helper));
                a64_emit_blr(emitter, A64_X16);
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_CBNZ, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, A64_X0, 0u, 0u);
                a64_emit_ldr_w(emitter, A64_X8, A64_X20, offsetof(VCPU, ip));
                a64_emit_chain_reg(emitter, A64_X8, stub->op_ip);
                break;
            }

            case A64_STUB_PUSH: {
                typedef uint32_t (*PushHelperFn)(VM *, VCPU *, uint32_t,
                                                 uint32_t);
                PushHelperFn helper = vm_jit_helper_push;
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_mov_w(emitter, A64_X2, stub->val_reg);
                a64_emit_mov_w_imm(emitter, A64_X3, emitter->code_page_pa);
                a64_emit_prepare_call(emitter);
                a64_emit_function_address(emitter, A64_X16,
                                          &helper, sizeof(helper));
                a64_emit_blr(emitter, A64_X16);
                const size_t resume_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_patch_cbz_to(emitter, resume_br, stub->resume_word,
                                 A64_X0, 0, 0);
                if (stub->ops_to_add != 0u) {
                    a64_emit_add_w_imm(emitter, A64_X21, A64_X21,
                                       stub->ops_to_add);
                }
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                break;
            }

            case A64_STUB_POP: {
                typedef uint64_t (*PopHelperFn)(VM *, VCPU *);
                PopHelperFn helper = vm_jit_helper_pop;
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_prepare_call(emitter);
                a64_emit_function_address(emitter, A64_X16,
                                          &helper, sizeof(helper));
                a64_emit_blr(emitter, A64_X16);
                /* High 32 bits of X0 are nonzero if stopped/panicked */
                a64_emit(emitter, 0xD360FC08u); /* lsr x8, x0, #32 */
                const size_t ok_br = emitter->count;
                a64_emit(emitter, 0u);
                if (stub->ops_to_add != 0u) {
                    a64_emit_add_w_imm(emitter, A64_X21, A64_X21,
                                       stub->ops_to_add);
                }
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                a64_patch_cbz_to(emitter, ok_br, emitter->count, A64_X8, 0, 0);

                const unsigned dst =
                    a64_dest_host_reg(emitter, stub->rd, A64_X10);
                a64_emit_mov_w(emitter, dst, A64_X0);
                a64_commit_guest_reg(emitter, stub->rd, dst);
                a64_emit_b_to(emitter, stub->resume_word);
                break;
            }

            case A64_STUB_DIV0: {
                typedef void (*Div0HelperFn)(VM *, VCPU *);
                Div0HelperFn helper = vm_jit_helper_div0;
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(
                    emitter, stub->op_ip,
                    stub->op_ip + (vm_addr_t)sizeof(uint64_t));
                a64_emit_prepare_call(emitter);
                a64_emit_function_address(emitter, A64_X16,
                                          &helper, sizeof(helper));
                a64_emit_blr(emitter, A64_X16);
                if (stub->ops_to_add != 0u) {
                    a64_emit_add_w_imm(emitter, A64_X21, A64_X21,
                                       stub->ops_to_add);
                }
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                break;
            }

            case A64_STUB_COND_EXT_EXIT: {
                if (stub->flags_mode != 0u) {
                    a64_emit_materialize_flags(emitter,
                                               (int)stub->flags_mode,
                                               stub->flags_res_reg);
                }
                a64_emit_chain_const(emitter, stub->target_ip, stub->op_ip);
                break;
            }

            case A64_STUB_BACKEDGE_EXIT: {
                a64_emit_flush_dirty_regs(emitter);
                a64_emit_guest_position_raw(emitter,
                                            stub->op_ip,
                                            stub->target_ip);
                const size_t exit_br = emitter->count;
                a64_emit(emitter, 0u);
                a64_add_fixup(emitter, A64_FIXUP_B, A64_FIXUP_TARGET_EXIT,
                              exit_br, 0u, 0u, 0u, 0u);
                break;
            }

            default:
                emitter->failed = 1;
                return;
        }
    }
}

#endif /* __aarch64__ */
