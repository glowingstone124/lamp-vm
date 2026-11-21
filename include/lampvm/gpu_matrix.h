#ifndef LAMPVM_GPU_MATRIX_H
#define LAMPVM_GPU_MATRIX_H

#include <stdint.h>

#define LAMP_GPU_MATRIX_ADD 1u
#define LAMP_GPU_MATRIX_MATMUL 2u
#define LAMP_GPU_MATRIX_TRANSPOSE 3u
#define LAMP_GPU_MATRIX_MAX_DIM 256u

/* Byte lengths for packed FP32 storage bindings A, B, C. A zero length
 * denotes an unused binding. Validate dimensions before multiplying. */
static inline int lamp_gpu_matrix_sizes(uint32_t pipeline, uint32_t m,
        uint32_t n, uint32_t k, uint32_t bytes[3]) {
    if (!m || m > LAMP_GPU_MATRIX_MAX_DIM || !n || n > LAMP_GPU_MATRIX_MAX_DIM)
        return 0;
    bytes[2] = m * n * 4u;
    if (pipeline == LAMP_GPU_MATRIX_MATMUL) {
        if (!k || k > LAMP_GPU_MATRIX_MAX_DIM) return 0;
        bytes[0] = m * k * 4u;
        bytes[1] = k * n * 4u;
    } else {
        if (k || (pipeline != LAMP_GPU_MATRIX_ADD && pipeline != LAMP_GPU_MATRIX_TRANSPOSE))
            return 0;
        bytes[0] = bytes[2];
        bytes[1] = pipeline == LAMP_GPU_MATRIX_ADD ? bytes[2] : 0u;
    }
    return 1;
}

#endif
