#ifndef VM_ENGINES_JIT_RUNTIME_H
#define VM_ENGINES_JIT_RUNTIME_H

#include <stdint.h>

#include "codegen.h"
#include "../../vm.h"

void vm_jit_runtime_logic_flags(VM *vm, VCPU *cpu, int32_t result);
void vm_jit_runtime_add_flags(VM *vm,
                              VCPU *cpu,
                              int32_t a,
                              int32_t b,
                              int32_t result);
void vm_jit_runtime_sub_flags(VM *vm,
                              VCPU *cpu,
                              int32_t a,
                              int32_t b,
                              int32_t result);

const VmJitRuntimeContext *vm_jit_empty_context(void);
void vm_jit_fast_tlb_invalidate(VmJitRuntimeContext *ctx);
void vm_jit_dispatch_invalidate(VmJitRuntimeContext *ctx);
void vm_jit_fast_tlb_fill(VM *vm,
                          VCPU *cpu,
                          vm_addr_t addr,
                          uint32_t pa,
                          int allow_write);

uint8_t vm_jit_mem_read8(VM *vm, VCPU *cpu, vm_addr_t addr);
uint16_t vm_jit_mem_read16(VM *vm, VCPU *cpu, vm_addr_t addr);
uint32_t vm_jit_mem_read32(VM *vm, VCPU *cpu, vm_addr_t addr);
uint32_t vm_jit_mem_write8(VM *vm,
                           VCPU *cpu,
                           vm_addr_t addr,
                           uint8_t value,
                           uint32_t code_page_pa);
uint32_t vm_jit_mem_write16(VM *vm,
                            VCPU *cpu,
                            vm_addr_t addr,
                            uint16_t value,
                            uint32_t code_page_pa);
uint32_t vm_jit_mem_write32(VM *vm,
                            VCPU *cpu,
                            vm_addr_t addr,
                            uint32_t value,
                            uint32_t code_page_pa);

uint32_t vm_jit_helper_call(VM *vm,
                            VCPU *cpu,
                            uint32_t ret_ip,
                            uint32_t target_ip,
                            uint32_t code_page_pa);
uint32_t vm_jit_helper_ret(VM *vm, VCPU *cpu);
uint32_t vm_jit_helper_push(VM *vm,
                            VCPU *cpu,
                            uint32_t value,
                            uint32_t code_page_pa);
uint64_t vm_jit_helper_pop(VM *vm, VCPU *cpu);
void vm_jit_helper_div0(VM *vm, VCPU *cpu);

#endif
