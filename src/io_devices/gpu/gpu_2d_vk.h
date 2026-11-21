#ifndef LAMP_GPU_2D_VK_H
#define LAMP_GPU_2D_VK_H
#include "gpu_2d.h"
typedef struct gpu_2d_vk gpu_2d_vk_t;
gpu_2d_vk_t *gpu_2d_vk_create(uint32_t max_pixels);
void gpu_2d_vk_destroy(gpu_2d_vk_t *vk);
int gpu_2d_vk_execute(gpu_2d_vk_t *vk, uint8_t *vram, uint32_t stride,
                     const gpu_2d_job_t *job);
const char *gpu_2d_vk_name(const gpu_2d_vk_t *vk);
#endif
