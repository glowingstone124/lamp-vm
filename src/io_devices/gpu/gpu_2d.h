#ifndef LAMP_GPU_2D_H
#define LAMP_GPU_2D_H

#include <stddef.h>
#include <stdint.h>

typedef struct gpu_2d gpu_2d_t;
enum { GPU_2D_FILL, GPU_2D_COPY, GPU_2D_RGB565 };
typedef struct gpu_2d_job {
    uint32_t op, offset, x, y, width, height, color;
    uint32_t src_x, src_y, src_width, src_height;
    const uint8_t *source;
} gpu_2d_job_t;

/* The caller owns VRAM and serializes direct CPU access against execute().
 * execute() serializes concurrent submissions and completes all writes before
 * returning. Backend is auto, software, metal (Apple), or vulkan. Threads: 1..32. */
gpu_2d_t *gpu_2d_create(uint8_t *vram, size_t bytes, uint32_t width,
                       uint32_t height, unsigned threads, const char *backend);
void gpu_2d_destroy(gpu_2d_t *engine);
int gpu_2d_execute(gpu_2d_t *engine, const gpu_2d_job_t *job);
uint64_t gpu_2d_hardware_jobs(const gpu_2d_t *engine);
uint64_t gpu_2d_parallel_jobs(const gpu_2d_t *engine);
const char *gpu_2d_device_name(const gpu_2d_t *engine);

/* Probe once at device setup, then serialize dispatch with 2D submissions. */
int gpu_matrix_available(gpu_2d_t *engine);
int gpu_matrix_dispatch(gpu_2d_t *engine, uint32_t pipeline, uint32_t m, uint32_t n,
                        uint32_t k, uint32_t invocations, const void *a, const void *b, void *c);
#endif
