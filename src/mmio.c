//
// Created by Max Wang on 2026/1/18.
//

#include "mmio.h"

#include "panic.h"

MMIO_Device *vm_find_mmio_slow(VM *vm, uint32_t addr) {
    static _Thread_local VM *cached_vm;
    static _Thread_local MMIO_Device *cached_dev;
    static _Thread_local uint32_t cached_start;
    static _Thread_local uint32_t cached_end;

    if (vm == cached_vm && cached_dev &&
        cached_dev->start == cached_start && cached_dev->end == cached_end &&
        addr >= cached_start && addr <= cached_end) {
        return cached_dev;
    }

    for (int i = 0; i < vm->mmio_count; i++) {
        MMIO_Device *dev = vm->mmio_devices[i];
        if (addr >= dev->start && addr <= dev->end) {
            cached_vm = vm;
            cached_dev = dev;
            cached_start = dev->start;
            cached_end = dev->end;
            return dev;
        }
    }
    cached_vm = vm;
    cached_dev = NULL;
    cached_start = 0u;
    cached_end = 0u;
    return NULL;
}

uint32_t vm_mmio_read32(VM* vm, uint32_t addr) {
    MMIO_Device *dev = find_mmio(vm,addr);
    if (!dev || !dev->read32) {
        panic(panic_format("READ32 invalid MMIO at 0x%08x", addr),vm);
        return 0;
    }
    return dev->read32(vm,addr);
}

void vm_mmio_write32(VM *vm, uint32_t addr, uint32_t val) {
    MMIO_Device *dev = find_mmio(vm,addr);
    if (!dev || !dev->write32) {
        panic(panic_format("WRITE32 invalid MMIO at 0x%08x", addr),vm);
        return;
    }
    dev->write32(vm,addr,val);
}
