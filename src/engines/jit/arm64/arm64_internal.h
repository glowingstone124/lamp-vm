#ifndef LAMP_VM_ARM64_INTERNAL_H
#define LAMP_VM_ARM64_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../code_memory.h"
#include "../codegen.h"
#include "../runtime.h"
#include "../../../flags.h"
#include "../../../vm.h"

#if defined(__aarch64__)

/*
 * ARM64 register allocations.
 *
 * Calling convention / guest mapping:
 *   X0..X4    - C helper argument passing & return value
 *   X8..X15   - Scratch & temporary registers
 *   X16       - Helper / chain branch target
 *   X19       - VM* pointer (callee-saved)
 *   X20       - VCPU* pointer (callee-saved)
 *   W21       - Guest instruction counter (callee-saved)
 *   X22       - VmJitRuntimeContext* pointer (callee-saved)
 *   W23..W28  - Block-level cached guest registers (callee-saved)
 *   X29       - Frame pointer (FP)
 *   X30       - Link register (LR)
 *   SP (31)   - Stack pointer (16-byte aligned)
 */
enum {
    A64_X0 = 0,
    A64_X1 = 1,
    A64_X2 = 2,
    A64_X3 = 3,
    A64_X4 = 4,
    A64_X8 = 8,
    A64_X9 = 9,
    A64_X10 = 10,
    A64_X11 = 11,
    A64_X12 = 12,
    A64_X13 = 13,
    A64_X14 = 14,
    A64_X15 = 15,
    A64_X16 = 16,
    A64_X19 = 19,
    A64_X20 = 20,
    A64_X21 = 21,
    A64_X22 = 22,
    A64_X23 = 23,
    A64_X24 = 24,
    A64_X25 = 25,
    A64_X26 = 26,
    A64_X27 = 27,
    A64_X28 = 28,
    A64_X29 = 29,
    A64_X30 = 30,
    A64_SP = 31,
    A64_WZR = 31,
};

/* ARM64 condition codes */
enum {
    A64_COND_EQ = 0u,
    A64_COND_NE = 1u,
    A64_COND_CS = 2u,
    A64_COND_CC = 3u,
    A64_COND_GE = 10u,
    A64_COND_LT = 11u,
    A64_COND_GT = 12u,
    A64_COND_LE = 13u,
};

enum {
    A64_MAX_WORDS = 2048u,
    A64_MAX_CACHED_REGS = 6u,
    A64_MAX_FIXUPS = VM_JIT_BLOCK_MAX_OPS * 8u,
    A64_MAX_STUBS = VM_JIT_BLOCK_MAX_OPS * 2u,
};

typedef enum A64FixupKind {
    A64_FIXUP_B,
    A64_FIXUP_TBZ,
    A64_FIXUP_TBNZ,
    A64_FIXUP_CBZ,
    A64_FIXUP_CBNZ,
    A64_FIXUP_BCOND,
} A64FixupKind;

typedef enum A64FixupTargetKind {
    A64_FIXUP_TARGET_OP,
    A64_FIXUP_TARGET_EXIT,
    A64_FIXUP_TARGET_STANDALONE_EPILOGUE,
    A64_FIXUP_TARGET_STUB,
} A64FixupTargetKind;

typedef struct A64BranchFixup {
    A64FixupKind kind;
    A64FixupTargetKind target_kind;

    size_t word_index;
    uint32_t target_index;

    unsigned rt;
    unsigned bit;
    unsigned condition;
} A64BranchFixup;

typedef enum A64StubKind {
    A64_STUB_LOAD8,
    A64_STUB_LOAD16,
    A64_STUB_LOAD32,
    A64_STUB_LOADS8,
    A64_STUB_LOADS16,
    A64_STUB_STORE8,
    A64_STUB_STORE16,
    A64_STUB_STORE32,
    A64_STUB_CALL,
    A64_STUB_CALLR,
    A64_STUB_RET,
    A64_STUB_PUSH,
    A64_STUB_POP,
    A64_STUB_DIV0,
    A64_STUB_COND_EXT_EXIT,
    A64_STUB_BACKEDGE_EXIT,
} A64StubKind;

typedef struct A64ColdStub {
    A64StubKind kind;
    vm_addr_t op_ip;
    vm_addr_t target_ip;
    size_t resume_word;
    uint32_t ops_to_add;
    uint8_t rd;
    uint8_t addr_reg;
    uint8_t val_reg;
    uint8_t flags_mode; /* 0=none, 1=add, 2=sub, 3=logic */
    uint8_t flags_res_reg;
} A64ColdStub;

typedef struct A64RegCache {
    int8_t guest_to_slot[REG_COUNT];
    uint8_t slot_guest[A64_MAX_CACHED_REGS];
    uint8_t slot_written[A64_MAX_CACHED_REGS];
    uint32_t count;
} A64RegCache;

typedef struct A64Emitter {
    uint32_t words[A64_MAX_WORDS];
    size_t count;

    A64BranchFixup fixups[A64_MAX_FIXUPS];
    size_t fixup_count;

    A64ColdStub stubs[A64_MAX_STUBS];
    size_t stub_count;
    size_t stub_words[A64_MAX_STUBS];

    A64RegCache reg_cache;

    const VmJitMemoryOps *memory;
    uint32_t code_page_pa;
    uint32_t pending_ops;
    int use_inline_fast_mem;
    int omit_flags;
    int failed;
} A64Emitter;

/* ========================================================================= */
/* Emitter & Low-level Instruction Generation (arm64_emitter.c)              */
/* ========================================================================= */

void a64_emit(A64Emitter *emitter, uint32_t word);

void a64_emit_stp_pre(A64Emitter *emitter,
                      unsigned rt,
                      unsigned rt2,
                      unsigned rn,
                      int byte_offset);

void a64_emit_ldp_post(A64Emitter *emitter,
                       unsigned rt,
                       unsigned rt2,
                       unsigned rn,
                       int byte_offset);

void a64_emit_mov_x(A64Emitter *emitter, unsigned rd, unsigned rm);
void a64_emit_mov_w(A64Emitter *emitter, unsigned rd, unsigned rm);
void a64_emit_mov_w_imm(A64Emitter *emitter, unsigned rd, uint32_t value);
void a64_emit_mov_x_imm(A64Emitter *emitter, unsigned rd, uint64_t value);

void a64_emit_ldr_w(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset);
void a64_emit_ldr_x(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset);
void a64_emit_str_w(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset);
void a64_emit_str_x(A64Emitter *emitter,
                    unsigned rt,
                    unsigned rn,
                    size_t byte_offset);

void a64_emit_ldrb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_ldrsb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_ldrh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_ldrsh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_ldr_w_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_ldr_x_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_strb_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_strh_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_str_w_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);
void a64_emit_str_x_uxtw(A64Emitter *emitter, unsigned rt, unsigned rn, unsigned rm);

void a64_emit_add_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_sub_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_add_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12);
void a64_emit_adds_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12);
void a64_emit_sub_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12);
void a64_emit_subs_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12);
void a64_emit_add_x_imm12_lsl12(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t imm12);
void a64_emit_add_x_lsl(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm, unsigned shift);
void a64_emit_cmp_w_imm(A64Emitter *emitter, unsigned rn, uint32_t imm12);
void a64_emit_cmp_w_lsr(A64Emitter *emitter, unsigned rn, unsigned rm, unsigned shift);
void a64_emit_adds_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_subs_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_mrs_nzcv(A64Emitter *emitter, unsigned rt);

void a64_emit_ubfx_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned lsb, unsigned width);
void a64_emit_sxtb_w(A64Emitter *emitter, unsigned rd, unsigned rn);
void a64_emit_sxth_w(A64Emitter *emitter, unsigned rd, unsigned rn);
void a64_emit_lsr_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift);
void a64_emit_lsl_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift);
void a64_emit_ror_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned shift);
void a64_emit_bfi_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned lsb, unsigned width);

void a64_emit_and_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_orr_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_eor_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_eor_w_lsr(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm, unsigned shift);
void a64_emit_mvn_w(A64Emitter *emitter, unsigned rd, unsigned rm);

int a64_encode_bitmask32(uint32_t imm, unsigned *immr_out, unsigned *imms_out);
void a64_emit_and_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t value);
void a64_emit_orr_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t value);
void a64_emit_eor_w_imm(A64Emitter *emitter, unsigned rd, unsigned rn, uint32_t value);
void a64_emit_tst_w_imm(A64Emitter *emitter, unsigned rn, uint32_t mask);

void a64_emit_lslv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_lsrv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_asrv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_rorv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_neg_w(A64Emitter *emitter, unsigned rd, unsigned rm);
void a64_emit_mul_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_udiv_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm);
void a64_emit_msub_w(A64Emitter *emitter, unsigned rd, unsigned rn, unsigned rm, unsigned ra);
void a64_emit_cset_w(A64Emitter *emitter, unsigned rd, unsigned condition);

void a64_emit_blr(A64Emitter *emitter, unsigned rn);
void a64_emit_br(A64Emitter *emitter, unsigned rn);
void a64_emit_function_address(A64Emitter *emitter,
                               unsigned rd,
                               const void *representation,
                               size_t representation_size);
void a64_emit_prepare_call(A64Emitter *emitter);

void a64_emit_logic_flags(A64Emitter *emitter, unsigned result_reg);
void a64_emit_arithmetic_flags(A64Emitter *emitter, int subtract);

size_t a64_reg_offset(unsigned guest_reg);
int a64_guest_reg_valid(unsigned guest_reg);

/* Guest register cache helpers */
unsigned a64_cached_host_reg(const A64Emitter *emitter, unsigned guest_reg);
unsigned a64_read_guest_reg(A64Emitter *emitter, unsigned guest_reg, unsigned scratch_reg);
unsigned a64_dest_host_reg(const A64Emitter *emitter, unsigned guest_reg, unsigned scratch_reg);
void a64_commit_guest_reg(A64Emitter *emitter, unsigned guest_reg, unsigned src_reg);
void a64_emit_load_cached_regs(A64Emitter *emitter);
void a64_emit_flush_dirty_regs(A64Emitter *emitter);

/* Lazy IP & batched op-count helpers */
void a64_emit_flush_pending_ops(A64Emitter *emitter);
void a64_emit_guest_position_raw(A64Emitter *emitter, vm_addr_t op_ip, vm_addr_t next_ip);
void a64_emit_guest_position(A64Emitter *emitter, const VM_DecodedOp *op);
void a64_emit_store_ip(A64Emitter *emitter, vm_addr_t target);
void a64_emit_chain_const(A64Emitter *emitter, vm_addr_t target_ip, vm_addr_t last_ip);
void a64_emit_chain_reg(A64Emitter *emitter, unsigned target_reg, vm_addr_t last_ip);

/* Cold stub management */
uint32_t a64_add_stub(A64Emitter *emitter, const A64ColdStub *stub);

/* ========================================================================= */
/* Branching, Fixups & Control Flow (arm64_branch.c)                         */
/* ========================================================================= */

void a64_patch_test_branch(A64Emitter *emitter,
                           size_t branch_index,
                           unsigned rt,
                           unsigned bit,
                           int branch_if_nonzero);

void a64_patch_cbz_to(A64Emitter *emitter,
                      size_t branch_index,
                      size_t target_word,
                      unsigned rt,
                      int branch_if_nonzero,
                      int is_64bit);

void a64_patch_cond_branch_to(A64Emitter *emitter,
                              size_t branch_index,
                              size_t target_word,
                              unsigned condition);

void a64_patch_b_to(A64Emitter *emitter,
                    size_t branch_index,
                    size_t target_word);

void a64_apply_fixups(A64Emitter *emitter,
                      const size_t *op_words,
                      uint32_t op_count,
                      size_t exit_word,
                      size_t standalone_epilogue_word);

void a64_emit_b_to(A64Emitter *emitter, size_t target_index);

int a64_is_branch(uint8_t op);
int a64_is_conditional_branch(uint8_t op);

void a64_add_fixup(A64Emitter *emitter,
                   A64FixupKind kind,
                   A64FixupTargetKind target_kind,
                   size_t word_index,
                   uint32_t target_index,
                   unsigned rt,
                   unsigned bit,
                   unsigned condition);

vm_addr_t a64_relative_target(const VM_DecodedOp *op);
int a64_direct_branch_target(const VM_DecodedOp *op, vm_addr_t *target);
int a64_find_block_target(const VmJitBlock *block,
                          vm_addr_t target,
                          uint32_t *target_index);

void a64_emit_flags_branch(A64Emitter *emitter,
                           uint8_t branch_op,
                           int invert,
                           A64FixupTargetKind target_kind,
                           uint32_t target_index);

unsigned a64_fused_cond_code(uint8_t branch_op, int subtract);

/* ========================================================================= */
/* Opcode Lowering & Cold Stubs (arm64_ops.c)                                */
/* ========================================================================= */

void a64_emit_one(A64Emitter *emitter,
                  const VM_DecodedOp *op);

int a64_try_emit_fused(A64Emitter *emitter,
                       const VmJitBlock *block,
                       uint32_t index,
                       const size_t *op_words,
                       const uint8_t *flags_live_in);

void a64_emit_cold_stubs(A64Emitter *emitter);

#endif /* __aarch64__ */

#endif /* LAMP_VM_ARM64_INTERNAL_H */
