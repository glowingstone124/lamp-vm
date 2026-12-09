//
// Created by Max Wang on 2025/12/28.
//
#ifndef VM_FETCH_H
#define VM_FETCH_H

#include <string.h>

#include "memory.h"
#include "vm.h"

/* Keep only translations. Reading the actual bytes on every hit lets the
 * guest patch its instructions without a coherence protocol. */
_Static_assert(VM_RAM_PAGE_SHIFT == 12u && VM_MMIO_PAGE_SHIFT == VM_RAM_PAGE_SHIFT,
               "fetch pages must match the guest MMU and MMIO pages");

static inline int vm_fetch_entry_matches(const VM_FetchCacheEntry *entry,
                                         vm_addr_t tag, uint64_t mmu_epoch,
                                         uint32_t mmio_epoch) {
    return entry->valid && entry->tag == tag && entry->mmu_epoch == mmu_epoch &&
           entry->mmio_epoch == mmio_epoch;
}

static inline int vm_fetch64_translated(VM *vm, VCPU *cpu, uint64_t *inst) {
    const vm_addr_t ip = (vm_addr_t)cpu->ip;
    const uint32_t offset = ip & VM_RAM_PAGE_MASK;
    const uint32_t page = ip >> VM_RAM_PAGE_SHIFT;
    VM_FetchCacheEntry *word_entry =
        &cpu->fetch_words[(ip >> 3u) & (VM_FETCH_WORD_ENTRIES - 1u)];
    VM_FetchCacheEntry *page_entry =
        &cpu->fetch_pages[page & (VM_FETCH_PAGE_ENTRIES - 1u)];
    const uint64_t mmu_epoch =
        atomic_load_explicit(&cpu->mmu_epoch, memory_order_acquire);
    const uint32_t mmio_epoch = (uint32_t)atomic_load_explicit(
        &vm->mmio_epoch, memory_order_acquire);
    if (vm_fetch_entry_matches(word_entry, ip, mmu_epoch, mmio_epoch)) {
        memcpy(inst, &vm->memory[word_entry->pa], sizeof(*inst));
    } else if (offset <= VM_RAM_PAGE_SIZE - sizeof(*inst) &&
               vm_fetch_entry_matches(page_entry, page, mmu_epoch, mmio_epoch)) {
        memcpy(inst, &vm->memory[page_entry->pa + offset], sizeof(*inst));
    } else {
        uint32_t pa;
        if (!vm_fetch64_exec_cpu_ex(vm, cpu, ip, inst, &pa)) {
            return 0;
        }
        if (offset <= VM_RAM_PAGE_SIZE - sizeof(*inst) && pa != UINT32_MAX) {
            const uint32_t base = pa & ~VM_RAM_PAGE_MASK;
            /* The default entry point shares its page with a timer. Cache
             * an exact word on mixed MMIO/RAM pages (and partial end pages);
             * one successful fetch proves nothing about other addresses. */
            const int whole_page =
                base <= vm->memory_size && VM_RAM_PAGE_SIZE <= vm->memory_size - base &&
                !vm_mmio_page_mapped(vm, base);
            if (mmu_epoch == atomic_load_explicit(&cpu->mmu_epoch, memory_order_acquire) &&
                mmio_epoch == (uint32_t)atomic_load_explicit(&vm->mmio_epoch,
                                                             memory_order_acquire)) {
                VM_FetchCacheEntry *entry = whole_page ? page_entry : word_entry;
                *entry = (VM_FetchCacheEntry){
                    .mmu_epoch = mmu_epoch, .mmio_epoch = mmio_epoch,
                    .tag = whole_page ? page : ip, .pa = whole_page ? base : pa,
                    .valid = 1u,
                };
            }
        }
    }
    cpu->last_ip = ip;
    cpu->ip = (size_t)(ip + (vm_addr_t)sizeof(*inst));
    return 1;
}

#endif // VM_FETCH_H
