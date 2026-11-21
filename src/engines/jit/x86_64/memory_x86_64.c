#include "../codegen.h"
#include "../runtime.h"

const VmJitMemoryOps *vm_jit_x86_64_memory_ops(void) {
    static const VmJitMemoryOps ops = {
        .read8 = vm_jit_mem_read8,
        .read32 = vm_jit_mem_read32,
        .write8 = vm_jit_mem_write8,
        .write32 = vm_jit_mem_write32,
        .read16 = vm_jit_mem_read16,
        .write16 = vm_jit_mem_write16,
    };
    return &ops;
}
