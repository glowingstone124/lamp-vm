#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "runtime.h"

#include "../engine_internal.h"
#include "../../interrupt.h"
#include "../../io_devices/mmu/mmu_mmio_register.h"
#include "../../memory.h"
#include "../../stack.h"

_Static_assert(sizeof(VmJitFastTlbEntry) == 16u,
               "VmJitFastTlbEntry must be 16 bytes");
_Static_assert(offsetof(VmJitFastTlbEntry, read_vpn) == 0u,
               "VmJitFastTlbEntry.read_vpn offset");
_Static_assert(offsetof(VmJitFastTlbEntry, write_vpn) == 4u,
               "VmJitFastTlbEntry.write_vpn offset");
_Static_assert(offsetof(VmJitFastTlbEntry, addend) == 8u,
               "VmJitFastTlbEntry.addend offset");
_Static_assert(sizeof(VmJitDispatchEntry) == 16u,
               "VmJitDispatchEntry must be 16 bytes");
_Static_assert(offsetof(VmJitDispatchEntry, start_ip) == 0u,
               "VmJitDispatchEntry.start_ip offset");
_Static_assert(offsetof(VmJitDispatchEntry, chain_entry) == 8u,
               "VmJitDispatchEntry.chain_entry offset");
_Static_assert(offsetof(VmJitRuntimeContext, exit_trampoline) ==
                   VM_JIT_CTX_EXIT_OFFSET,
               "VmJitRuntimeContext.exit_trampoline offset");
_Static_assert(offsetof(VmJitRuntimeContext, fast_tlb) ==
                   VM_JIT_CTX_FAST_TLB_OFFSET,
               "VmJitRuntimeContext.fast_tlb offset");
_Static_assert(offsetof(VmJitRuntimeContext, dispatch) ==
                   VM_JIT_CTX_DISPATCH_OFFSET,
               "VmJitRuntimeContext.dispatch offset");

static VmJitRuntimeContext g_empty_jit_ctx;
static pthread_once_t g_empty_jit_ctx_once = PTHREAD_ONCE_INIT;

void vm_jit_fast_tlb_invalidate(VmJitRuntimeContext *ctx) {
    if (!ctx) {
        return;
    }
    for (uint32_t i = 0u; i < VM_JIT_FAST_TLB_ENTRIES; i++) {
        ctx->fast_tlb[i].read_vpn = UINT32_MAX;
        ctx->fast_tlb[i].write_vpn = UINT32_MAX;
        ctx->fast_tlb[i].addend = 0u;
    }
}

void vm_jit_dispatch_invalidate(VmJitRuntimeContext *ctx) {
    if (!ctx) {
        return;
    }
    for (uint32_t i = 0u; i < VM_JIT_DISPATCH_ENTRIES; i++) {
        ctx->dispatch[i].start_ip = UINT32_MAX;
        ctx->dispatch[i].reserved = 0u;
        ctx->dispatch[i].chain_entry = NULL;
    }
}

static void vm_jit_init_empty_ctx(void) {
    g_empty_jit_ctx.exit_trampoline = NULL;
    g_empty_jit_ctx.reserved = 0u;
    vm_jit_fast_tlb_invalidate(&g_empty_jit_ctx);
    vm_jit_dispatch_invalidate(&g_empty_jit_ctx);
}

const VmJitRuntimeContext *vm_jit_empty_context(void) {
    (void)pthread_once(&g_empty_jit_ctx_once, vm_jit_init_empty_ctx);
    return &g_empty_jit_ctx;
}

void vm_jit_runtime_logic_flags(VM *vm, VCPU *cpu, int32_t result) {
    vm_engine_update_logic_flags(vm, result, cpu);
}

void vm_jit_runtime_add_flags(VM *vm,
                              VCPU *cpu,
                              int32_t a,
                              int32_t b,
                              int32_t result) {
    vm_engine_update_add_flags(vm, a, b, result, cpu);
}

void vm_jit_runtime_sub_flags(VM *vm,
                              VCPU *cpu,
                              int32_t a,
                              int32_t b,
                              int32_t result) {
    vm_engine_update_sub_flags(vm, a, b, result, cpu);
}

static uint32_t vm_jit_core_id(const VM *vm, const VCPU *cpu) {
    if (!vm || !cpu || cpu->core_id < 0 ||
        cpu->core_id >= (int)VM_MAX_CORES ||
        (vm->smp_cores > 0 && cpu->core_id >= vm->smp_cores)) {
        return 0u;
    }
    return (uint32_t)cpu->core_id;
}

static int vm_jit_page_is_plain_ram_full(const VM *vm, uint32_t ppn) {
    uint32_t page;
    uint8_t mask;
    unsigned char page_bits;
    if (!vm || vm->mmio_page_map_ready == 0u ||
        ppn >= vm->memory_size || VM_RAM_PAGE_SIZE > vm->memory_size - ppn) {
        return 0;
    }
    page = ppn >> VM_MMIO_PAGE_SHIFT;
    mask = (uint8_t)(1u << (page & 7u));
    page_bits = atomic_load_explicit(&vm->mmio_page_map[page >> 3u],
                                     memory_order_relaxed);
    return (page_bits & mask) == 0u;
}

void vm_jit_fast_tlb_fill(VM *vm,
                          VCPU *cpu,
                          vm_addr_t addr,
                          uint32_t pa,
                          int allow_write) {
    VmJitRuntimeContext *ctx;
    uint32_t vpn;
    uint32_t ppn;
    VmJitFastTlbEntry *slot;

    if (!vm || !cpu || !cpu->jit_state) {
        return;
    }
    ppn = pa & ~VM_RAM_PAGE_MASK;
    if (!vm_jit_page_is_plain_ram_full(vm, ppn)) {
        return;
    }
    ctx = (VmJitRuntimeContext *)cpu->jit_state;
    vpn = addr >> VM_RAM_PAGE_SHIFT;
    slot = &ctx->fast_tlb[vpn & VM_JIT_FAST_TLB_MASK];
    slot->addend = (uintptr_t)vm->memory + (uintptr_t)ppn -
                   ((uintptr_t)vpn << VM_RAM_PAGE_SHIFT);
    slot->read_vpn = vpn;
    if (allow_write && !vm_ram_is_code_page(vm, ppn)) {
        slot->write_vpn = vpn;
    } else {
        slot->write_vpn = UINT32_MAX;
    }
}

static int vm_jit_translate_fast(VM *vm,
                                 VCPU *cpu,
                                 vm_addr_t addr,
                                 uint32_t len,
                                 uint32_t access,
                                 uint32_t *pa_out,
                                 int *writable_out) {
    const uint32_t core_id = vm_jit_core_id(vm, cpu);
    VCPU *canonical_cpu;
    uint32_t vpn;
    VM_TlbEntry *entry;
    uint64_t epoch;
    uint32_t required;
    uint32_t root;

    if (!vm || !cpu || !pa_out || len == 0u) {
        return 0;
    }
    if (((addr & VM_RAM_PAGE_MASK) + len) > VM_RAM_PAGE_SIZE) {
        return 0;
    }
    if ((vm->mmu.ctrl[core_id] & MMU_CTRL_ENABLE) == 0u) {
        *pa_out = addr;
        if (writable_out) {
            *writable_out = 1;
        }
        return 1;
    }
    if (!vm->cpus) {
        return 0;
    }
    canonical_cpu = &vm->cpus[core_id];
    vpn = addr >> VM_RAM_PAGE_SHIFT;
    entry = &canonical_cpu->tlb[vpn & (VM_MMU_TLB_ENTRIES - 1u)];
    epoch = atomic_load_explicit(&canonical_cpu->mmu_epoch,
                                 memory_order_acquire);
    root = (uint32_t)(vm->mmu.root[core_id] & 0xFFFFF000ull);
    required = MMU_PTE_P;
    if ((access & VM_MMU_ACC_WRITE) != 0u) {
        required |= MMU_PTE_W;
    }
    if (entry->valid == 0u || entry->epoch != epoch || entry->vpn != vpn ||
        entry->root != root || (entry->perms & required) != required) {
        uint32_t translated_pa = 0u;
        if (!vm_mmu_translate_access_cpu(vm, cpu, addr, access, &translated_pa)) {
            return 0;
        }
        if (entry->valid == 0u || entry->vpn != vpn || entry->root != root) {
            *pa_out = translated_pa;
            if (writable_out) {
                *writable_out = (access & VM_MMU_ACC_WRITE) != 0u;
            }
            return 1;
        }
    }
    *pa_out = entry->ppn | (addr & VM_RAM_PAGE_MASK);
    if (writable_out) {
        *writable_out = (entry->perms & MMU_PTE_W) != 0u;
    }
    return 1;
}

uint8_t vm_jit_mem_read8(VM *vm, VCPU *cpu, vm_addr_t addr) {
    uint32_t pa = 0u;
    int writable = 0;
    if (vm_jit_translate_fast(vm, cpu, addr, 1u, VM_MMU_ACC_READ,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, writable);
        return vm->memory[pa];
    }
    return vm_read8_cpu(vm, cpu, addr);
}

uint16_t vm_jit_mem_read16(VM *vm, VCPU *cpu, vm_addr_t addr) {
    uint32_t pa = 0u;
    int writable = 0;
    vm_engine_ensure_halfword_aligned_or_panic(vm, addr, "LOAD16");
    if (atomic_is_vm_stopped(vm)) {
        return 0u;
    }
    if (vm_jit_translate_fast(vm, cpu, addr, 2u, VM_MMU_ACC_READ,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, writable);
        return (uint16_t)((uint16_t)vm->memory[pa] |
                          ((uint16_t)vm->memory[pa + 1u] << 8u));
    }
    return (uint16_t)((uint16_t)vm_read8_cpu(vm, cpu, addr) |
                      ((uint16_t)vm_read8_cpu(vm, cpu, addr + 1u) << 8u));
}

uint32_t vm_jit_mem_read32(VM *vm, VCPU *cpu, vm_addr_t addr) {
    uint32_t pa = 0u;
    int writable = 0;
    if (vm_jit_translate_fast(vm, cpu, addr, 4u, VM_MMU_ACC_READ,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, writable);
        return load_le32(&vm->memory[pa]);
    }
    return vm_read32_cpu(vm, cpu, addr);
}

uint32_t vm_jit_mem_write8(VM *vm,
                           VCPU *cpu,
                           vm_addr_t addr,
                           uint8_t value,
                           uint32_t code_page_pa) {
    uint32_t pa = 0u;
    int writable = 0;
    if (vm_jit_translate_fast(vm, cpu, addr, 1u, VM_MMU_ACC_WRITE,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        const uint32_t page_pa = pa & ~VM_RAM_PAGE_MASK;
        vm->memory[pa] = value;
        if (vm_ram_is_code_page(vm, page_pa) || page_pa == code_page_pa) {
            vm_ram_mark_written(vm, pa, sizeof(value));
            return 1u;
        }
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, 1);
        return 0u;
    }
    const uint64_t generation =
        vm_ram_page_generation_acquire(vm, code_page_pa);
    const uint64_t code_epoch = vm_ram_code_write_epoch_acquire(vm);
    const uint64_t mmu_epoch = atomic_load_explicit(&cpu->mmu_epoch,
                                                    memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    vm_write8_cpu(vm, cpu, addr, value);
    return generation != vm_ram_page_generation_acquire(vm, code_page_pa) ||
           code_epoch != vm_ram_code_write_epoch_acquire(vm) ||
           mmu_epoch != atomic_load_explicit(&cpu->mmu_epoch,
                                             memory_order_acquire) ||
           mmio_epoch != (uint32_t)atomic_load_explicit(
               &vm->mmio_epoch, memory_order_acquire) ||
           atomic_is_vm_stopped(vm);
}

uint32_t vm_jit_mem_write16(VM *vm,
                            VCPU *cpu,
                            vm_addr_t addr,
                            uint16_t value,
                            uint32_t code_page_pa) {
    uint32_t pa = 0u;
    int writable = 0;
    vm_engine_ensure_halfword_aligned_or_panic(vm, addr, "STORE16");
    if (atomic_is_vm_stopped(vm)) {
        return 1u;
    }
    if (vm_jit_translate_fast(vm, cpu, addr, 2u, VM_MMU_ACC_WRITE,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        const uint32_t page_pa = pa & ~VM_RAM_PAGE_MASK;
        vm->memory[pa] = (uint8_t)(value & 0xFFu);
        vm->memory[pa + 1u] = (uint8_t)(value >> 8u);
        if (vm_ram_is_code_page(vm, page_pa) || page_pa == code_page_pa) {
            vm_ram_mark_written(vm, pa, sizeof(value));
            return 1u;
        }
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, 1);
        return 0u;
    }
    const uint64_t generation =
        vm_ram_page_generation_acquire(vm, code_page_pa);
    const uint64_t code_epoch = vm_ram_code_write_epoch_acquire(vm);
    const uint64_t mmu_epoch = atomic_load_explicit(&cpu->mmu_epoch,
                                                    memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    vm_write8_cpu(vm, cpu, addr, (uint8_t)(value & 0xFFu));
    vm_write8_cpu(vm, cpu, addr + 1u, (uint8_t)(value >> 8u));
    return generation != vm_ram_page_generation_acquire(vm, code_page_pa) ||
           code_epoch != vm_ram_code_write_epoch_acquire(vm) ||
           mmu_epoch != atomic_load_explicit(&cpu->mmu_epoch,
                                             memory_order_acquire) ||
           mmio_epoch != (uint32_t)atomic_load_explicit(
               &vm->mmio_epoch, memory_order_acquire) ||
           atomic_is_vm_stopped(vm);
}

uint32_t vm_jit_mem_write32(VM *vm,
                            VCPU *cpu,
                            vm_addr_t addr,
                            uint32_t value,
                            uint32_t code_page_pa) {
    uint32_t pa = 0u;
    int writable = 0;
    if (vm_jit_translate_fast(vm, cpu, addr, 4u, VM_MMU_ACC_WRITE,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        const uint32_t page_pa = pa & ~VM_RAM_PAGE_MASK;
        store_le32(&vm->memory[pa], value);
        if (vm_ram_is_code_page(vm, page_pa) || page_pa == code_page_pa) {
            vm_ram_mark_written(vm, pa, sizeof(value));
            return 1u;
        }
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, 1);
        return 0u;
    }
    const uint64_t generation =
        vm_ram_page_generation_acquire(vm, code_page_pa);
    const uint64_t code_epoch = vm_ram_code_write_epoch_acquire(vm);
    const uint64_t mmu_epoch = atomic_load_explicit(&cpu->mmu_epoch,
                                                    memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    vm_write32_cpu(vm, cpu, addr, value);
    return generation != vm_ram_page_generation_acquire(vm, code_page_pa) ||
           code_epoch != vm_ram_code_write_epoch_acquire(vm) ||
           mmu_epoch != atomic_load_explicit(&cpu->mmu_epoch,
                                             memory_order_acquire) ||
           mmio_epoch != (uint32_t)atomic_load_explicit(
               &vm->mmio_epoch, memory_order_acquire) ||
           atomic_is_vm_stopped(vm);
}

uint32_t vm_jit_helper_call(VM *vm,
                            VCPU *cpu,
                            uint32_t ret_ip,
                            uint32_t target_ip,
                            uint32_t code_page_pa) {
    uint32_t pa = 0u;
    int writable = 0;
    if (!vm || !cpu) {
        return 1u;
    }
    if (cpu->csp <= 0 || cpu->csp > CALL_STACK_SIZE) {
        panic("Call stack overflow", vm);
        return 1u;
    }
    cpu->csp--;
    const vm_addr_t addr = cpu->call_stack_base + (vm_addr_t)(cpu->csp * 8);
    if (vm_jit_translate_fast(vm, cpu, addr, 8u, VM_MMU_ACC_WRITE,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        const uint32_t page_pa = pa & ~VM_RAM_PAGE_MASK;
        store_le64(&vm->memory[pa], (uint64_t)ret_ip);
        cpu->ip = (size_t)target_ip;
        if (vm_ram_is_code_page(vm, page_pa) || page_pa == code_page_pa) {
            vm_ram_mark_written(vm, pa, sizeof(uint64_t));
            return 1u;
        }
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, 1);
        return 0u;
    }
    const uint64_t code_epoch = vm_ram_code_write_epoch_acquire(vm);
    const uint64_t mmu_epoch = atomic_load_explicit(&cpu->mmu_epoch,
                                                    memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    vm_write64_cpu(vm, cpu, addr, (uint64_t)ret_ip);
    cpu->ip = (size_t)target_ip;
    return code_epoch != vm_ram_code_write_epoch_acquire(vm) ||
           mmu_epoch != atomic_load_explicit(&cpu->mmu_epoch,
                                             memory_order_acquire) ||
           mmio_epoch != (uint32_t)atomic_load_explicit(
               &vm->mmio_epoch, memory_order_acquire) ||
           atomic_is_vm_stopped(vm);
}

uint32_t vm_jit_helper_ret(VM *vm, VCPU *cpu) {
    uint32_t pa = 0u;
    int writable = 0;
    if (!vm || !cpu) {
        return 1u;
    }
    if (cpu->csp < 0 || cpu->csp >= CALL_STACK_SIZE) {
        panic("Call stack underflow", vm);
        return 1u;
    }
    const vm_addr_t addr = cpu->call_stack_base + (vm_addr_t)(cpu->csp * 8);
    uint64_t ret_addr;
    if (vm_jit_translate_fast(vm, cpu, addr, 8u, VM_MMU_ACC_READ,
                              &pa, &writable) &&
        vm_jit_page_is_plain_ram_full(vm, pa & ~VM_RAM_PAGE_MASK)) {
        vm_jit_fast_tlb_fill(vm, cpu, addr, pa, writable);
        ret_addr = load_le64(&vm->memory[pa]);
    } else {
        ret_addr = vm_read64_cpu(vm, cpu, addr);
        if (atomic_is_vm_stopped(vm)) {
            return 1u;
        }
    }
    cpu->csp++;
    cpu->ip = (size_t)(vm_addr_t)ret_addr;
    return 0u;
}

uint32_t vm_jit_helper_push(VM *vm,
                            VCPU *cpu,
                            uint32_t value,
                            uint32_t code_page_pa) {
    if (!vm || !cpu) {
        return 1u;
    }
    if (cpu->dsp <= 0 || cpu->dsp > DATA_STACK_SIZE) {
        panic("Data stack overflow", vm);
        return 1u;
    }
    cpu->dsp--;
    const vm_addr_t addr = cpu->data_stack_base + (vm_addr_t)(cpu->dsp * 4);
    return vm_jit_mem_write32(vm, cpu, addr, value, code_page_pa);
}

uint64_t vm_jit_helper_pop(VM *vm, VCPU *cpu) {
    if (!vm || !cpu) {
        return 1ull << 32u;
    }
    if (cpu->dsp < 0 || cpu->dsp >= DATA_STACK_SIZE) {
        panic("Data stack underflow", vm);
        return 1ull << 32u;
    }
    const vm_addr_t addr = cpu->data_stack_base + (vm_addr_t)(cpu->dsp * 4);
    const uint32_t val = vm_jit_mem_read32(vm, cpu, addr);
    if (atomic_is_vm_stopped(vm)) {
        return 1ull << 32u;
    }
    cpu->dsp++;
    return (uint64_t)val;
}

void vm_jit_helper_div0(VM *vm, VCPU *cpu) {
    (void)cpu;
    trigger_interrupt(vm, INT_DIVIDE_BY_ZERO);
}
