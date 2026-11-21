#ifndef VM_GPU_H
#define VM_GPU_H

#include <stdint.h>

#include "../../vm.h"
#include "../../../include/lampvm/device_abi.h"

/* Stable host-backend boundary. A platform implementation registers an
 * opcode during VM setup, keeps its own state in opaque, and consumes the
 * guest's argument snapshot synchronously. Registration is intentionally not
 * allowed to replace an existing handler. */
typedef struct gpu_command_context {
    VM *vm;
    uint8_t *vram;
    uint32_t vram_size;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    const uint32_t *args;
} gpu_command_context_t;

typedef uint32_t (*gpu_command_handler_t)(
    const gpu_command_context_t *context, void *opaque);

int gpu_device_init(VM *vm);
void gpu_device_shutdown(VM *vm);
int gpu_device_register_command(VM *vm, uint32_t opcode,
                                uint32_t capabilities,
                                gpu_command_handler_t handler, void *opaque);
int gpu_device_unregister_command(VM *vm, uint32_t opcode,
                                  gpu_command_handler_t handler, void *opaque);

#endif /* VM_GPU_H */
