#include <stdint.h>

#include "engine_internal.h"
#include "../fetch.h"

uint32_t vm_engine_execute_cached(VM *vm, VCPU *cpu) {
    uint64_t instruction;

    if (!cpu) {
        panic("No active CPU context\n", vm);
        return 1u;
    }
    if (!vm_fetch64_translated(vm, cpu, &instruction)) {
        return 1u;
    }
    vm_engine_execute_instruction(vm, cpu, instruction);
    return 1u;
}
