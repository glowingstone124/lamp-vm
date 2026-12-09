#include <stdint.h>

#include "engine_internal.h"
#include "../memory.h"

uint32_t vm_engine_execute_classic(VM *vm, VCPU *cpu) {
    uint64_t instruction = 0u;

    if (!cpu) {
        panic("No active CPU context\n", vm);
        return 1u;
    }

    const vm_addr_t ip = (vm_addr_t)cpu->ip;
    cpu->last_ip = ip;
    if (!vm_fetch64_exec_cpu(vm, cpu, ip, &instruction)) {
        return 1u;
    }
    cpu->ip = (size_t)(ip + (vm_addr_t)sizeof(instruction));
    vm_engine_execute_instruction(vm, cpu, instruction);
    return 1u;
}
