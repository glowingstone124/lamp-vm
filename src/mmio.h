//
// Created by Max Wang on 2026/1/18.
//

#ifndef VM_MMIO_H
#define VM_MMIO_H
#include "vm.h"

MMIO_Device *vm_find_mmio_slow(VM *vm, uint32_t addr);

static inline int vm_mmio_page_mapped(VM *vm, uint32_t addr) {
    /* Plain RAM is overwhelmingly the common case. Reject it before touching
     * the out-of-line TLS-backed MMIO cache. Keeping the TLS variables out of
     * this function also prevents the compiler from resolving them eagerly on
     * a plain-RAM access. */
    if (vm->mmio_page_map_ready != 0u) {
        const uint32_t page = addr >> VM_MMIO_PAGE_SHIFT;
        const uint8_t mask = (uint8_t)(1u << (page & 7u));
        const unsigned char page_bits =
            atomic_load_explicit(&vm->mmio_page_map[page >> 3u],
                                 memory_order_relaxed);
        if ((page_bits & mask) == 0u) {
            return 0;
        }
        /* A dynamically relocated BAR publishes its range before setting the
         * page bit with release ordering. Keep the overwhelmingly common RAM
         * miss to a relaxed byte load, and acquire only on a possible MMIO
         * hit before inspecting device descriptors. */
        atomic_thread_fence(memory_order_acquire);
    }
    return 1;
}

static inline MMIO_Device *find_mmio(VM *vm, uint32_t addr) {
    const uint32_t page = addr >> VM_MMIO_PAGE_SHIFT;
    uintptr_t table_bits;
    uintptr_t device_bits;
    MMIO_Device *dev;

    if (!vm_mmio_page_mapped(vm, addr)) {
        return NULL;
    }
    table_bits = atomic_load_explicit(
        &vm->mmio_page_tables[page >> VM_MMIO_RADIX_BITS],
        memory_order_acquire);
    if (table_bits == 0u) {
        return vm_find_mmio_slow(vm, addr);
    }
    device_bits = atomic_load_explicit(
        &((VM_MmioPageTable *)table_bits)->devices[page & VM_MMIO_RADIX_MASK],
        memory_order_acquire);
    if (device_bits == 0u || device_bits == VM_MMIO_PAGE_COLLISION) {
        return vm_find_mmio_slow(vm, addr);
    }
    dev = (MMIO_Device *)device_bits;
    if (addr >= dev->start && addr <= dev->end) {
        return dev;
    }
    /* A monotonic index can retain a relocated BAR's old page. */
    return vm_find_mmio_slow(vm, addr);
}


uint32_t vm_mmio_read32(VM* vm, uint32_t addr);
void vm_mmio_write32(VM* vm, uint32_t addr, uint32_t val);
#endif //VM_MMIO_H
