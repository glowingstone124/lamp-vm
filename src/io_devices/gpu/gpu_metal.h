#ifndef LAMP_GPU_METAL_H
#define LAMP_GPU_METAL_H

#include "gpu_2d.h"

typedef struct gpu_metal gpu_metal_t;
gpu_metal_t *gpu_metal_create(uint32_t pixels);
void gpu_metal_destroy(gpu_metal_t *gpu);
const char *gpu_metal_name(gpu_metal_t *gpu);
/* The engine serializes all access to these shared staging buffers. */
int gpu_metal_draw(gpu_metal_t *gpu, uint8_t *vram, uint32_t stride, const gpu_2d_job_t *job);
int gpu_metal_matrix(gpu_metal_t *gpu, uint32_t pipeline, uint32_t m, uint32_t n, uint32_t k,
                     uint32_t invocations, const void *a, const void *b, void *c);

#endif
