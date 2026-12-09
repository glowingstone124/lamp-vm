#ifndef LAMP_VM_X86_64_INTERNAL_H
#define LAMP_VM_X86_64_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../code_memory.h"
#include "../codegen.h"
#include "../runtime.h"
#include "../../../flags.h"
#include "../../../vm.h"

#if defined(__x86_64__)

/*
 * x86-64 System V AMD64 ABI register allocations.
 *
 *   RAX (0)  - Scratch / return value / div low
 *   RCX (1)  - Scratch / shift count (CL) / 4th arg
 *   RDX (2)  - Scratch / div high / 3rd arg
 *   RBX (3)  - VCPU* pointer (callee-saved)
 *   RSP (4)  - Stack pointer (16-byte aligned before every CALL)
 *   RBP (5)  - Frame pointer (callee-saved)
 *   RSI (6)  - Scratch / 2nd arg
 *   RDI (7)  - Scratch / 1st arg
 *   R8  (8)  - Scratch / 5th arg
 *   R9  (9)  - Cached guest reg slot 3 (caller-saved; reloaded after C calls)
 *   R10 (10) - Cached guest reg slot 1 (caller-saved; reloaded after C calls)
 *   R11 (11) - Cached guest reg slot 2 (caller-saved; reloaded after C calls)
 *   R12 (12) - VM* pointer (callee-saved)
 *   R13 (13) - Executed guest instruction counter R13D (callee-saved)
 *   R14 (14) - VmJitRuntimeContext* pointer (callee-saved)
 *   R15 (15) - Cached guest reg slot 0 (callee-saved)
 */
enum {
    X64_RAX = 0,
    X64_RCX = 1,
    X64_RDX = 2,
    X64_RBX = 3,
    X64_RSP = 4,
    X64_RBP = 5,
    X64_RSI = 6,
    X64_RDI = 7,
    X64_R8  = 8,
    X64_R9  = 9,
    X64_R10 = 10,
    X64_R11 = 11,
    X64_R12 = 12,
    X64_R13 = 13,
    X64_R14 = 14,
    X64_R15 = 15,
};

/* x86-64 condition codes (low 4 bits of 0F 8x / 0F 9x) */
enum {
    X64_CC_O  = 0x0u,
    X64_CC_NO = 0x1u,
    X64_CC_C  = 0x2u, /* B / NAE */
    X64_CC_NC = 0x3u, /* AE / NB */
    X64_CC_Z  = 0x4u, /* E */
    X64_CC_NZ = 0x5u, /* NE */
    X64_CC_S  = 0x8u,
    X64_CC_NS = 0x9u,
    X64_CC_L  = 0xCu,
    X64_CC_GE = 0xDu,
    X64_CC_LE = 0xEu,
    X64_CC_G  = 0xFu,
};

enum {
    X64_MAX_BYTES = 8192u,
    X64_MAX_CACHED_REGS = 4u,
    X64_MAX_FIXUPS = VM_JIT_BLOCK_MAX_OPS * 8u,
    X64_MAX_STUBS = VM_JIT_BLOCK_MAX_OPS * 2u,
};

typedef enum X64FixupTargetKind {
    X64_FIXUP_TARGET_OP,
    X64_FIXUP_TARGET_EXIT,
    X64_FIXUP_TARGET_STUB,
} X64FixupTargetKind;

typedef struct X64Rel32Fixup {
    X64FixupTargetKind target_kind;
    size_t disp_offset; /* byte offset of 4-byte rel32 field */
    uint32_t target_index;
} X64Rel32Fixup;

typedef enum X64StubKind {
    X64_STUB_LOAD8,
    X64_STUB_LOAD16,
    X64_STUB_LOAD32,
    X64_STUB_LOADS8,
    X64_STUB_LOADS16,
    X64_STUB_STORE8,
    X64_STUB_STORE16,
    X64_STUB_STORE32,
    X64_STUB_CALL,
    X64_STUB_CALLR,
    X64_STUB_RET,
    X64_STUB_PUSH,
    X64_STUB_POP,
    X64_STUB_DIV0,
    X64_STUB_COND_EXT_EXIT,
    X64_STUB_BACKEDGE_EXIT,
} X64StubKind;

typedef struct X64ColdStub {
    X64StubKind kind;
    vm_addr_t op_ip;
    vm_addr_t target_ip;
    size_t resume_offset;
    uint32_t ops_to_add;
    uint8_t rd;
    uint8_t val_reg;
    uint8_t flags_mode; /* 0=none, 1=arith(EFLAGS), 2=logic(res_reg) */
    uint8_t flags_res_reg;
} X64ColdStub;

typedef struct X64RegCache {
    int8_t guest_to_slot[REG_COUNT];
    uint8_t slot_guest[X64_MAX_CACHED_REGS];
    uint8_t slot_written[X64_MAX_CACHED_REGS];
    uint32_t count;
} X64RegCache;

typedef struct X64Emitter {
    uint8_t bytes[X64_MAX_BYTES];
    size_t count;

    X64Rel32Fixup fixups[X64_MAX_FIXUPS];
    size_t fixup_count;

    X64ColdStub stubs[X64_MAX_STUBS];
    size_t stub_count;
    size_t stub_offsets[X64_MAX_STUBS];

    X64RegCache reg_cache;

    const VmJitMemoryOps *memory;
    uint32_t code_page_pa;
    uint32_t pending_ops;
    int use_inline_fast_mem;
    int omit_flags;
    int failed;
} X64Emitter;

/* ========================================================================= */
/* Low-level x86-64 Instruction Encoder (x86_64_emitter.c)                   */
/* ========================================================================= */

void x64_emit_u8(X64Emitter *e, uint8_t b);
void x64_emit_u32(X64Emitter *e, uint32_t v);
void x64_emit_u64(X64Emitter *e, uint64_t v);

void x64_emit_push_r64(X64Emitter *e, unsigned r);
void x64_emit_pop_r64(X64Emitter *e, unsigned r);
void x64_emit_ret(X64Emitter *e);
void x64_emit_mfence(X64Emitter *e);
void x64_emit_pause(X64Emitter *e);

void x64_emit_mov_r64_r64(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_mov_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_mov_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm);
void x64_emit_mov_r64_imm64(X64Emitter *e, unsigned dst, uint64_t imm);

void x64_emit_mov_r32_m32(X64Emitter *e, unsigned dst, unsigned base, int32_t disp);
void x64_emit_mov_r64_m64(X64Emitter *e, unsigned dst, unsigned base, int32_t disp);
void x64_emit_mov_m32_r32(X64Emitter *e, unsigned base, int32_t disp, unsigned src);
void x64_emit_mov_m64_r64(X64Emitter *e, unsigned base, int32_t disp, unsigned src);
void x64_emit_mov_m64_imm32(X64Emitter *e, unsigned base, int32_t disp, int32_t imm);

/* Indexed memory ops: [base + index] or [base + index + disp] */
void x64_emit_mov_r32_sib32(X64Emitter *e, unsigned dst, unsigned base, unsigned index, int32_t disp);
void x64_emit_mov_r64_sib64(X64Emitter *e, unsigned dst, unsigned base, unsigned index, int32_t disp);
void x64_emit_movzx_r32_sib8(X64Emitter *e, unsigned dst, unsigned base, unsigned index);
void x64_emit_movsx_r32_sib8(X64Emitter *e, unsigned dst, unsigned base, unsigned index);
void x64_emit_movzx_r32_sib16(X64Emitter *e, unsigned dst, unsigned base, unsigned index);
void x64_emit_movsx_r32_sib16(X64Emitter *e, unsigned dst, unsigned base, unsigned index);
void x64_emit_mov_sib8_r8(X64Emitter *e, unsigned base, unsigned index, unsigned src);
void x64_emit_mov_sib16_r16(X64Emitter *e, unsigned base, unsigned index, unsigned src);
void x64_emit_mov_sib32_r32(X64Emitter *e, unsigned base, unsigned index, unsigned src);
void x64_emit_mov_sib64_r64(X64Emitter *e, unsigned base, unsigned index, unsigned src);
void x64_emit_cmp_sib32_r32(X64Emitter *e, unsigned base, unsigned index, int32_t disp, unsigned reg);

void x64_emit_movzx_r32_r8(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_movsx_r32_r8(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_movsx_r32_r16(X64Emitter *e, unsigned dst, unsigned src);

void x64_emit_lea_r32_disp(X64Emitter *e, unsigned dst, unsigned base, int32_t disp);
void x64_emit_lea_r32_sib(X64Emitter *e, unsigned dst, unsigned base,
                          unsigned index, unsigned shift, int32_t disp);

/* 32-bit ALU reg-reg and reg-imm */
void x64_emit_add_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_sub_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_cmp_r32_r32(X64Emitter *e, unsigned lhs, unsigned rhs);
void x64_emit_and_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_or_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_xor_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_test_r32_r32(X64Emitter *e, unsigned lhs, unsigned rhs);
void x64_emit_test_r64_r64(X64Emitter *e, unsigned lhs, unsigned rhs);
void x64_emit_imul_r32_r32(X64Emitter *e, unsigned dst, unsigned src);
void x64_emit_not_r32(X64Emitter *e, unsigned r);
void x64_emit_div_r32(X64Emitter *e, unsigned divisor_reg);

void x64_emit_add_r64_imm32(X64Emitter *e, unsigned dst, int32_t imm);
void x64_emit_sub_r64_imm32(X64Emitter *e, unsigned dst, int32_t imm);
void x64_emit_add_r32_imm32(X64Emitter *e, unsigned dst, int32_t imm);
void x64_emit_sub_r32_imm32(X64Emitter *e, unsigned dst, int32_t imm);
void x64_emit_cmp_r32_imm32(X64Emitter *e, unsigned lhs, int32_t imm);
void x64_emit_and_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm);
void x64_emit_or_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm);
void x64_emit_xor_r32_imm32(X64Emitter *e, unsigned dst, uint32_t imm);
void x64_emit_test_r32_imm32(X64Emitter *e, unsigned lhs, uint32_t imm);
void x64_emit_test_r8_imm8(X64Emitter *e, unsigned lhs, uint8_t imm);

/* Shifts & rotates (op_ext: 0=ROL, 1=ROR, 4=SHL, 5=SHR, 7=SAR) */
void x64_emit_shift_r32_imm8(X64Emitter *e, unsigned op_ext, unsigned dst, uint8_t count);
void x64_emit_shift_r32_cl(X64Emitter *e, unsigned op_ext, unsigned dst);
void x64_emit_shr_r64_imm8(X64Emitter *e, unsigned dst, uint8_t count);

void x64_emit_setcc(X64Emitter *e, unsigned cc, unsigned dst_r8);

/* Branches & calls */
size_t x64_emit_jmp_rel32(X64Emitter *e);
size_t x64_emit_jcc_rel32(X64Emitter *e, unsigned cc);
void x64_patch_rel32_to(X64Emitter *e, size_t disp_offset, size_t target_offset);
void x64_emit_jmp_to(X64Emitter *e, size_t target_offset);
void x64_emit_jcc_to(X64Emitter *e, unsigned cc, size_t target_offset);
void x64_emit_call_r64(X64Emitter *e, unsigned r);
void x64_emit_jmp_r64(X64Emitter *e, unsigned r);
void x64_emit_function_address(X64Emitter *e,
                               unsigned rd,
                               const void *representation,
                               size_t representation_size);

void x64_add_fixup(X64Emitter *e,
                   X64FixupTargetKind target_kind,
                   size_t disp_offset,
                   uint32_t target_index);
void x64_apply_fixups(X64Emitter *e,
                      const size_t *op_offsets,
                      uint32_t op_count,
                      size_t exit_offset);

/* Register cache & guest state helpers */
int x64_guest_reg_valid(unsigned guest_reg);
int32_t x64_reg_offset(unsigned guest_reg);
unsigned x64_slot_host_reg(uint32_t slot);
unsigned x64_cached_host_reg(const X64Emitter *e, unsigned guest_reg);
unsigned x64_read_guest_reg(X64Emitter *e, unsigned guest_reg, unsigned scratch_reg);
unsigned x64_dest_host_reg(const X64Emitter *e, unsigned guest_reg, unsigned scratch_reg);
void x64_commit_guest_reg(X64Emitter *e, unsigned guest_reg, unsigned src_reg);
void x64_emit_load_cached_regs(X64Emitter *e);
void x64_emit_flush_dirty_regs(X64Emitter *e);
void x64_emit_reload_caller_saved_cached_regs(X64Emitter *e);

/* Lazy IP, batched ops, flags, and block chaining */
void x64_emit_flush_pending_ops(X64Emitter *e);
void x64_emit_guest_position_raw(X64Emitter *e, vm_addr_t op_ip, vm_addr_t next_ip);
void x64_emit_guest_position(X64Emitter *e, const VM_DecodedOp *op);
void x64_emit_arithmetic_flags(X64Emitter *e);
void x64_emit_logic_flags(X64Emitter *e, unsigned result_reg);
void x64_emit_chain_reg_no_flush(X64Emitter *e, unsigned target_reg, vm_addr_t last_ip);
void x64_emit_chain_reg(X64Emitter *e, unsigned target_reg, vm_addr_t last_ip);
void x64_emit_chain_const(X64Emitter *e, vm_addr_t target_ip, vm_addr_t last_ip);

uint32_t x64_add_stub(X64Emitter *e, const X64ColdStub *stub);

/* Branch helpers */
int x64_is_conditional_branch(uint8_t op);
int x64_is_branch(uint8_t op);
vm_addr_t x64_relative_target(const VM_DecodedOp *op);
int x64_direct_branch_target(const VM_DecodedOp *op, vm_addr_t *target);
int x64_find_block_target(const VmJitBlock *block,
                          vm_addr_t target,
                          uint32_t *target_index);
unsigned x64_fused_cc(uint8_t branch_op);
size_t x64_emit_flags_jcc(X64Emitter *e, uint8_t branch_op, int invert);

/* Opcode lowering & cold stubs (x86_64_ops.c) */
void x64_emit_one(X64Emitter *e, const VM_DecodedOp *op);
int x64_try_emit_fused(X64Emitter *e,
                       const VmJitBlock *block,
                       uint32_t index,
                       const size_t *op_offsets,
                       const uint8_t *flags_live_in);
void x64_emit_cold_stubs(X64Emitter *e);

#endif /* __x86_64__ */

#endif /* LAMP_VM_X86_64_INTERNAL_H */
