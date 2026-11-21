#ifndef VM_ENGINES_JIT_CODEGEN_H
#define VM_ENGINES_JIT_CODEGEN_H

#include <stddef.h>
#include <stdint.h>

#include "../../vm.h"

#define VM_JIT_BLOCK_MAX_OPS 64u
#define VM_JIT_NATIVE_LOOP_BUDGET 1024u
#define VM_JIT_ENTRY_MAX_INSTRUCTIONS \
    (VM_JIT_NATIVE_LOOP_BUDGET + VM_JIT_BLOCK_MAX_OPS)

#define VM_JIT_FAST_TLB_BITS 8u
#define VM_JIT_FAST_TLB_ENTRIES (1u << VM_JIT_FAST_TLB_BITS)
#define VM_JIT_FAST_TLB_MASK (VM_JIT_FAST_TLB_ENTRIES - 1u)

#define VM_JIT_DISPATCH_BITS 11u
#define VM_JIT_DISPATCH_ENTRIES (1u << VM_JIT_DISPATCH_BITS)
#define VM_JIT_DISPATCH_MASK (VM_JIT_DISPATCH_ENTRIES - 1u)

typedef struct VmJitFastTlbEntry {
    uint32_t read_vpn;
    uint32_t write_vpn;
    uintptr_t addend;
} VmJitFastTlbEntry;

typedef struct VmJitDispatchEntry {
    uint32_t start_ip;
    uint32_t reserved;
    void *chain_entry;
} VmJitDispatchEntry;

/*
 * Embedded at offset 0 of VmJitCpuState (pointed to by cpu->jit_state).
 * Field offsets are relied upon directly by ARM64 and x86-64 JIT codegen:
 *   0x0000: exit_trampoline (8 bytes) + reserved (8 bytes)
 *   0x0010: fast_tlb[256]   (256 * 16 = 4096 bytes)
 *   0x1010: dispatch[2048]  (2048 * 16 = 32768 bytes)
 */
typedef struct VmJitRuntimeContext {
    void *exit_trampoline;
    uint64_t reserved;
    VmJitFastTlbEntry fast_tlb[VM_JIT_FAST_TLB_ENTRIES];
    VmJitDispatchEntry dispatch[VM_JIT_DISPATCH_ENTRIES];
} VmJitRuntimeContext;

#define VM_JIT_CTX_EXIT_OFFSET 0u
#define VM_JIT_CTX_FAST_TLB_OFFSET 16u
#define VM_JIT_CTX_DISPATCH_OFFSET (16u + VM_JIT_FAST_TLB_ENTRIES * 16u)

typedef uint32_t (*VmJitEntryFn)(VM *vm, VCPU *cpu);
typedef uint32_t (*VmJitTrampolineFn)(VM *vm,
                                      VCPU *cpu,
                                      VmJitRuntimeContext *ctx,
                                      void *chain_entry);
typedef uint8_t (*VmJitRead8Fn)(VM *vm, VCPU *cpu, vm_addr_t addr);
typedef uint16_t (*VmJitRead16Fn)(VM *vm, VCPU *cpu, vm_addr_t addr);
typedef uint32_t (*VmJitRead32Fn)(VM *vm, VCPU *cpu, vm_addr_t addr);
typedef uint32_t (*VmJitWrite8Fn)(VM *vm,
                                  VCPU *cpu,
                                  vm_addr_t addr,
                                  uint8_t value,
                                  uint32_t code_page_pa);
typedef uint32_t (*VmJitWrite16Fn)(VM *vm,
                                   VCPU *cpu,
                                   vm_addr_t addr,
                                   uint16_t value,
                                   uint32_t code_page_pa);
typedef uint32_t (*VmJitWrite32Fn)(VM *vm,
                                   VCPU *cpu,
                                   vm_addr_t addr,
                                   uint32_t value,
                                   uint32_t code_page_pa);

/*
 * Guest-memory behavior belongs to the target backend.  Fast plain-RAM and
 * TLB-hit accesses are lowered inline via VmJitRuntimeContext::fast_tlb when
 * using the backend's default memory ops; misses, MMIO, framebuffer, code-page
 * writes, unaligned accesses, and custom test hooks fall back through this
 * table.
 */
typedef struct VmJitMemoryOps {
    VmJitRead8Fn read8;
    VmJitRead32Fn read32;
    VmJitWrite8Fn write8;
    VmJitWrite32Fn write32;
    VmJitRead16Fn read16;
    VmJitWrite16Fn write16;
} VmJitMemoryOps;

typedef struct VmJitBlock {
    uint64_t mmu_epoch;
    uint64_t code_page_generation;
    vm_addr_t start_ip;
    uint32_t host_pa;
    uint32_t mmio_epoch;
    uint16_t count;
    uint8_t reserved[2];
    uint64_t raw[VM_JIT_BLOCK_MAX_OPS];
    VM_DecodedOp ops[VM_JIT_BLOCK_MAX_OPS];
} VmJitBlock;

typedef struct VmJitCode {
    void *mapping;
    size_t mapping_size;
    size_t code_size;
    VmJitEntryFn entry;
    void *chain_entry;
    uint8_t arena_backed;
} VmJitCode;

typedef struct VmJitBackend {
    const char *name;
    int (*available)(void);
    int (*supports_opcode)(uint8_t op);
    int (*terminates_block)(uint8_t op);
    int (*compile)(const VmJitBlock *block,
                   const VmJitMemoryOps *memory,
                   VmJitCode *out);
    int (*compile_trampoline)(VmJitCode *out,
                              VmJitTrampolineFn *enter_out,
                              void **exit_out);
    const VmJitMemoryOps *(*memory_ops)(void);
} VmJitBackend;

const VmJitBackend *vm_jit_codegen_host_backend(void);

/* Both target paths are always present in the abstract dispatcher. */
const VmJitBackend *vm_jit_arm64_backend(void);
const VmJitBackend *vm_jit_x86_64_backend(void);
const VmJitMemoryOps *vm_jit_arm64_memory_ops(void);
const VmJitMemoryOps *vm_jit_x86_64_memory_ops(void);

#endif
