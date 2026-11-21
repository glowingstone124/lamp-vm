#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "jit.h"

#include "../engine.h"
#include "code_memory.h"
#include "codegen.h"
#include "runtime.h"
#include "../../memory.h"
#include "../../panic.h"
#include "../../interrupt.h"

enum {
    VM_JIT_QUANTUM_MAX = VM_JIT_NATIVE_LOOP_BUDGET,
    VM_JIT_CACHE_WAYS = 4u,
    VM_JIT_CACHE_SETS = 512u,
    VM_JIT_CACHE_ENTRIES = VM_JIT_CACHE_WAYS * VM_JIT_CACHE_SETS,
    VM_JIT_CODE_SLOT_BYTES = 8192u,
};

typedef struct VmJitCacheEntry {
    VmJitBlock block;
    VmJitCode code;
    uint8_t valid;
} VmJitCacheEntry;

/*
 * VmJitRuntimeContext MUST remain at offset 0 so cpu->jit_state can be
 * dereferenced directly as VmJitRuntimeContext* by JIT code and runtime
 * helpers without exposing VmJitCpuState outside jit.c.
 */
typedef struct VmJitCpuState {
    VmJitRuntimeContext ctx;
    const VmJitBackend *backend;
    const VmJitMemoryOps *memory;
    VmJitCodeArena arena;
    VmJitCode trampoline_code;
    VmJitTrampolineFn trampoline_enter;
    uint64_t cached_mmu_epoch;
    uint64_t cached_code_write_epoch;
    uint32_t cached_mmio_epoch;
    uint8_t next_way[VM_JIT_CACHE_SETS];
    VmJitCacheEntry entries[VM_JIT_CACHE_ENTRIES];
} VmJitCpuState;

_Static_assert(offsetof(VmJitCpuState, ctx) == 0u,
               "VmJitCpuState.ctx must be at offset 0");

static void vm_jit_sync_epochs(const VM *vm,
                               const VCPU *cpu,
                               VmJitCpuState *state) {
    const uint64_t mmu_epoch =
        atomic_load_explicit(&cpu->mmu_epoch, memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    const uint64_t code_write_epoch = vm_ram_code_write_epoch_acquire(vm);

    if (mmu_epoch != state->cached_mmu_epoch ||
        mmio_epoch != state->cached_mmio_epoch ||
        code_write_epoch != state->cached_code_write_epoch) {
        vm_jit_fast_tlb_invalidate(&state->ctx);
        vm_jit_dispatch_invalidate(&state->ctx);
        state->cached_mmu_epoch = mmu_epoch;
        state->cached_mmio_epoch = mmio_epoch;
        state->cached_code_write_epoch = code_write_epoch;
    }
}

static int vm_jit_block_valid(const VM *vm,
                              const VCPU *cpu,
                              const VmJitCacheEntry *entry) {
    const VmJitBlock *block;
    size_t byte_count;
    if (!vm || !cpu || !entry || entry->valid == 0u || !entry->code.entry) {
        return 0;
    }
    block = &entry->block;
    if (block->count == 0u || block->start_ip != (vm_addr_t)cpu->ip ||
        block->mmu_epoch != atomic_load_explicit(&cpu->mmu_epoch,
                                                 memory_order_acquire) ||
        block->code_page_generation !=
            vm_ram_page_generation_acquire(vm, block->host_pa) ||
        block->mmio_epoch !=
            (uint32_t)atomic_load_explicit(&vm->mmio_epoch,
                                           memory_order_acquire)) {
        return 0;
    }
    byte_count = (size_t)block->count * sizeof(uint64_t);
    if (block->host_pa >= vm->memory_size ||
        byte_count > vm->memory_size - block->host_pa) {
        return 0;
    }
    return 1;
}

static int vm_jit_build_block(VM *vm,
                              VCPU *cpu,
                              const VmJitBackend *backend,
                              VmJitBlock *block) {
    if (!vm || !cpu || !backend || !block) {
        return 0;
    }
    const vm_addr_t start_ip = (vm_addr_t)cpu->ip;
    if (start_ip == UINT32_MAX) {
        return 0;
    }
    const vm_addr_t start_page = start_ip & ~0xFFFu;
    const uint64_t mmu_epoch_before =
        atomic_load_explicit(&cpu->mmu_epoch, memory_order_acquire);
    const uint32_t mmio_epoch_before =
        (uint32_t)atomic_load_explicit(&vm->mmio_epoch,
                                       memory_order_acquire);
    uint32_t first_host_pa = UINT32_MAX;
    uint64_t generation_before;
    uint64_t generation_after;
    uint8_t count = 0u;
    memset(block, 0, sizeof(*block));
    for (uint32_t i = 0u; i < VM_JIT_BLOCK_MAX_OPS; i++) {
        const vm_addr_t ip = start_ip + i * (vm_addr_t)sizeof(uint64_t);
        uint32_t host_pa = UINT32_MAX;
        uint64_t inst;
        VM_DecodedOp decoded;

        if ((ip & ~0xFFFu) != start_page ||
            !vm_fetch64_exec_cpu_ex(vm, cpu, ip, &inst, &host_pa) ||
            host_pa == UINT32_MAX) {
            break;
        }
        if (i == 0u) {
            first_host_pa = host_pa;
        } else if (host_pa != first_host_pa + i * sizeof(uint64_t)) {
            break;
        }

        decoded.ip = ip;
        decoded.op = (uint8_t)((inst >> 56u) & 0xFFu);
        decoded.rd = (uint8_t)((inst >> 48u) & 0xFFu);
        decoded.rs1 = (uint8_t)((inst >> 40u) & 0xFFu);
        decoded.rs2 = (uint8_t)((inst >> 32u) & 0xFFu);
        decoded.imm = (int32_t)(inst & 0xFFFFFFFFu);
        if (!backend->supports_opcode(decoded.op)) {
            break;
        }

        block->raw[count] = inst;
        block->ops[count] = decoded;
        count++;
        if (backend->terminates_block(decoded.op)) {
            break;
        }
    }

    if (count == 0u || first_host_pa == UINT32_MAX ||
        mmu_epoch_before != atomic_load_explicit(&cpu->mmu_epoch,
                                                 memory_order_acquire) ||
        mmio_epoch_before !=
            (uint32_t)atomic_load_explicit(&vm->mmio_epoch,
                                           memory_order_acquire)) {
        return 0;
    }
    /* Mark this physical page as containing compiled code BEFORE snapshotting
     * its generation and re-checking instruction bytes so any concurrent write
     * cannot bypass invalidation. */
    vm_ram_mark_code_page(vm, first_host_pa);
    generation_before = vm_ram_page_generation_acquire(vm, first_host_pa);
    if (generation_before == UINT64_MAX) {
        return 0;
    }
    for (uint32_t i = 0u; i < count; i++) {
        if (load_le64(&vm->memory[first_host_pa + i * sizeof(uint64_t)]) !=
            block->raw[i]) {
            return 0;
        }
    }
    generation_after = vm_ram_page_generation_acquire(vm, first_host_pa);
    if (generation_before != generation_after) {
        return 0;
    }
    block->start_ip = start_ip;
    block->host_pa = first_host_pa;
    block->mmu_epoch = mmu_epoch_before;
    block->code_page_generation = generation_after;
    block->mmio_epoch = mmio_epoch_before;
    block->count = count;
    return 1;
}

static void vm_jit_cache_entry_clear(VmJitCpuState *state,
                                     VmJitCacheEntry *entry) {
    if (!entry) {
        return;
    }
    if (state && entry->valid != 0u) {
        const size_t idx =
            ((size_t)entry->block.start_ip >> 3u) & VM_JIT_DISPATCH_MASK;
        if (state->ctx.dispatch[idx].chain_entry == entry->code.chain_entry) {
            state->ctx.dispatch[idx].start_ip = UINT32_MAX;
            state->ctx.dispatch[idx].chain_entry = NULL;
        }
    }
    entry->valid = 0u;
    vm_jit_code_destroy(&entry->code);
    memset(&entry->block, 0, sizeof(entry->block));
}

static VmJitCpuState *vm_jit_cpu_state(VM *vm, VCPU *cpu) {
    const VmJitBackend *backend;
    VmJitCpuState *state;
    if (!vm || !cpu) {
        return NULL;
    }
    vm_ram_enable_write_tracking(vm);
    if (cpu->jit_state) {
        return (VmJitCpuState *)cpu->jit_state;
    }
    backend = vm_jit_codegen_host_backend();
    if (!backend || !backend->available || !backend->available() ||
        !backend->memory_ops) {
        return NULL;
    }
    state = calloc(1u, sizeof(*state));
    if (!state) {
        return NULL;
    }
    state->backend = backend;
    state->memory = backend->memory_ops();
    if (!state->memory) {
        free(state);
        return NULL;
    }
    vm_jit_fast_tlb_invalidate(&state->ctx);
    vm_jit_dispatch_invalidate(&state->ctx);
    /* Allocate one extra slot at index VM_JIT_CACHE_ENTRIES for the shared
     * enter/exit trampoline. */
    if (!vm_jit_code_arena_init(&state->arena,
                                VM_JIT_CACHE_ENTRIES + 1u,
                                VM_JIT_CODE_SLOT_BYTES)) {
        free(state);
        return NULL;
    }
    for (size_t i = 0u; i < VM_JIT_CACHE_ENTRIES; i++) {
        if (!vm_jit_code_assign_slot(&state->arena, i,
                                     &state->entries[i].code)) {
            vm_jit_code_arena_destroy(&state->arena);
            free(state);
            return NULL;
        }
    }
    if (backend->compile_trampoline) {
        if (!vm_jit_code_assign_slot(&state->arena,
                                     VM_JIT_CACHE_ENTRIES,
                                     &state->trampoline_code) ||
            !backend->compile_trampoline(&state->trampoline_code,
                                         &state->trampoline_enter,
                                         &state->ctx.exit_trampoline)) {
            vm_jit_code_arena_destroy(&state->arena);
            free(state);
            return NULL;
        }
    }
    cpu->jit_state = state;
    return state;
}

static VmJitCacheEntry *vm_jit_select_entry(VmJitCpuState *state,
                                            vm_addr_t ip) {
    const size_t set = ((size_t)ip >> 3u) & (VM_JIT_CACHE_SETS - 1u);
    const size_t base = set * VM_JIT_CACHE_WAYS;

    for (size_t way = 0u; way < VM_JIT_CACHE_WAYS; way++) {
        VmJitCacheEntry *entry = &state->entries[base + way];
        if (entry->valid != 0u && entry->block.start_ip == ip) {
            return entry;
        }
    }
    for (size_t way = 0u; way < VM_JIT_CACHE_WAYS; way++) {
        VmJitCacheEntry *entry = &state->entries[base + way];
        if (entry->valid == 0u) {
            return entry;
        }
    }

    const size_t way = state->next_way[set]++ & (VM_JIT_CACHE_WAYS - 1u);
    return &state->entries[base + way];
}

static VmJitCacheEntry *vm_jit_lookup_or_compile(VM *vm,
                                                 VCPU *cpu,
                                                 VmJitCpuState *state) {
    VmJitCacheEntry *entry = vm_jit_select_entry(state, (vm_addr_t)cpu->ip);
    if (!vm_jit_block_valid(vm, cpu, entry)) {
        vm_jit_cache_entry_clear(state, entry);
        if (!vm_jit_build_block(vm, cpu, state->backend, &entry->block)) {
            vm_jit_cache_entry_clear(state, entry);
            return NULL;
        }
        /* Marking a brand-new code page bumps jit_code_write_epoch; sync fast
         * tables so no stale fast_tlb write entry can target the new code page. */
        vm_jit_sync_epochs(vm, cpu, state);
        if (!state->backend->compile(&entry->block,
                                     state->memory,
                                     &entry->code)) {
            vm_jit_cache_entry_clear(state, entry);
            return NULL;
        }
        entry->valid = 1u;
        if (!vm_jit_block_valid(vm, cpu, entry)) {
            vm_jit_cache_entry_clear(state, entry);
            return NULL;
        }
    }
    return entry;
}

uint32_t vm_engine_execute_jit(VM *vm, VCPU *cpu) {
    VmJitCpuState *state;
    uint32_t total = 0u;

    if (!cpu) {
        panic("No active CPU context\n", vm);
        return 1u;
    }
#if defined(VM_DEBUG)
    /* Preserve exact per-op tracing/counting in instrumentation builds. */
    return vm_engine_execute_cached(vm, cpu);
#endif
    state = vm_jit_cpu_state(vm, cpu);
    if (!state) {
        return vm_engine_execute_cached(vm, cpu);
    }

    vm_jit_sync_epochs(vm, cpu, state);

    while (total < VM_JIT_QUANTUM_MAX && !atomic_is_vm_stopped(vm)) {
        const vm_addr_t ip = (vm_addr_t)cpu->ip;
        VmJitDispatchEntry *slot =
            &state->ctx.dispatch[(ip >> 3u) & VM_JIT_DISPATCH_MASK];
        uint32_t executed;

        if (state->trampoline_enter &&
            slot->start_ip == ip && slot->chain_entry != NULL) {
            executed = state->trampoline_enter(vm, cpu, &state->ctx,
                                               slot->chain_entry);
            vm_jit_sync_epochs(vm, cpu, state);
            if (executed == 0u || executed > VM_JIT_ENTRY_MAX_INSTRUCTIONS) {
                vm_jit_dispatch_invalidate(&state->ctx);
                if (total == 0u) {
                    return vm_engine_execute_cached(vm, cpu);
                }
                break;
            }
            total += executed;
            if (vm_interrupt_pending_fast(vm, cpu)) {
                break;
            }
            continue;
        }

        VmJitCacheEntry *entry = vm_jit_lookup_or_compile(vm, cpu, state);
        if (!entry) {
            if (atomic_is_vm_stopped(vm)) {
                return total != 0u ? total : 1u;
            }
            if (total == 0u) {
                return vm_engine_execute_cached(vm, cpu);
            }
            break;
        }

        if (state->trampoline_enter && entry->code.chain_entry) {
            slot->start_ip = entry->block.start_ip;
            slot->chain_entry = entry->code.chain_entry;
            executed = state->trampoline_enter(vm, cpu, &state->ctx,
                                               entry->code.chain_entry);
        } else {
            executed = entry->code.entry(vm, cpu);
        }

        vm_jit_sync_epochs(vm, cpu, state);
        if (executed == 0u || executed > VM_JIT_ENTRY_MAX_INSTRUCTIONS) {
            vm_jit_cache_entry_clear(state, entry);
            if (total == 0u) {
                return vm_engine_execute_cached(vm, cpu);
            }
            break;
        }
        total += executed;
        if (vm_interrupt_pending_fast(vm, cpu)) {
            break;
        }
    }
    return total != 0u ? total : vm_engine_execute_cached(vm, cpu);
}

void vm_jit_destroy_cpu(VCPU *cpu) {
    VmJitCpuState *state;
    if (!cpu || !cpu->jit_state) {
        return;
    }
    state = (VmJitCpuState *)cpu->jit_state;
    for (size_t i = 0u;
         i < sizeof(state->entries) / sizeof(state->entries[0]);
         i++) {
        vm_jit_cache_entry_clear(state, &state->entries[i]);
    }
    vm_jit_code_destroy(&state->trampoline_code);
    vm_jit_code_arena_destroy(&state->arena);
    free(state);
    cpu->jit_state = NULL;
}
