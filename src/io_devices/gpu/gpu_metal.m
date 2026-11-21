#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gpu_metal.h"
#include "../../../include/lampvm/gpu_matrix.h"
#include "gpu_metal_source.h"
#include <stdio.h>
#include <string.h>

@interface LampMetalGPU : NSObject {
@public
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> draw, matrix;
    id<MTLBuffer> inputA, inputB, output;
    char name[256];
}
@end
@implementation LampMetalGPU
@end

static id<MTLComputePipelineState> make_pipeline(id<MTLDevice> device, id<MTLLibrary> library,
                                                 NSString *name) {
    id<MTLFunction> function = [library newFunctionWithName:name];
    if (!function) return nil;
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
    if (!pipeline) fprintf(stderr, "Metal pipeline %s: %s\n", name.UTF8String, error.localizedDescription.UTF8String);
    return pipeline;
}

gpu_metal_t *gpu_metal_create(uint32_t pixels) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return NULL;
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@LAMP_METAL_SOURCE options:nil error:&error];
        if (!lib) {
            fprintf(stderr, "Metal compiler: %s\n", error.localizedDescription.UTF8String);
            return NULL;
        }
        LampMetalGPU *gpu = [LampMetalGPU new];
        gpu->queue = [device newCommandQueue];
        gpu->draw = make_pipeline(device, lib, @"draw_2d");
        gpu->matrix = make_pipeline(device, lib, @"matrix_f32");
        NSUInteger matrixBytes = LAMP_GPU_MATRIX_MAX_DIM * LAMP_GPU_MATRIX_MAX_DIM * sizeof(float);
        NSUInteger bytes = MAX(matrixBytes, (NSUInteger)pixels * 4u);
        gpu->inputA = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        gpu->inputB = [device newBufferWithLength:matrixBytes options:MTLResourceStorageModeShared];
        gpu->output = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!gpu->queue || !gpu->draw || !gpu->matrix || !gpu->inputA || !gpu->inputB || !gpu->output)
            return NULL;
        snprintf(gpu->name, sizeof(gpu->name), "%s", device.name.UTF8String);
        return (__bridge_retained void *)gpu;
    }
}

void gpu_metal_destroy(gpu_metal_t *handle) {
    (void)(__bridge_transfer LampMetalGPU *)(void *)handle;
}

const char *gpu_metal_name(gpu_metal_t *handle) {
    LampMetalGPU *gpu = (__bridge LampMetalGPU *)(void *)handle;
    return gpu->name;
}

static int dispatch(LampMetalGPU *gpu, id<MTLComputePipelineState> pipeline, const uint32_t *params,
                    size_t size, uint32_t count) {
    id<MTLCommandBuffer> cmd = [gpu->queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [cmd computeCommandEncoder];
    if (!encoder) return 0;
    [encoder setComputePipelineState:pipeline];
    [encoder setBuffer:gpu->inputA offset:0 atIndex:0];
    [encoder setBuffer:gpu->inputB offset:0 atIndex:1];
    [encoder setBuffer:gpu->output offset:0 atIndex:2];
    [encoder setBytes:params length:size atIndex:3];
    NSUInteger width = pipeline.threadExecutionWidth;
    [encoder dispatchThreadgroups:MTLSizeMake((count + width - 1) / width, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
    [encoder endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}

int gpu_metal_matrix(gpu_metal_t *handle, uint32_t op, uint32_t m, uint32_t n, uint32_t k,
                     uint32_t invocations, const void *a, const void *b, void *c) {
    @autoreleasepool {
        uint32_t bytes[3];
        if (!handle || !lamp_gpu_matrix_sizes(op, m, n, k, bytes) || !a || !c || (bytes[1] && !b))
            return 0;
        LampMetalGPU *gpu = (__bridge LampMetalGPU *)(void *)handle;
        memcpy(gpu->inputA.contents, a, bytes[0]);
        if (bytes[1]) memcpy(gpu->inputB.contents, b, bytes[1]);
        uint32_t count = invocations ? MIN(invocations, m * n) : m * n;
        uint32_t params[] = {op, m, n, k, count};
        if (!dispatch(gpu, gpu->matrix, params, sizeof(params), count)) return 0;
        const float *result = gpu->output.contents;
        if (op == LAMP_GPU_MATRIX_TRANSPOSE && count < m * n) {
            /* A prefix of input elements covers a prefix of each output row. */
            for (uint32_t col = 0; col < n; ++col) {
                uint32_t rows = count / n + (col < count % n);
                memcpy((uint8_t *)c + col * m * sizeof(float), result + col * m, rows * sizeof(float));
            }
        } else {
            memcpy(c, result, count * sizeof(float));
        }
        return 1;
    }
}

int gpu_metal_draw(gpu_metal_t *handle, uint8_t *vram, uint32_t stride, const gpu_2d_job_t *j) {
    @autoreleasepool {
        LampMetalGPU *gpu = (__bridge LampMetalGPU *)(void *)handle;
        uint32_t *src = gpu->inputA.contents;
        if (j->op == GPU_2D_COPY) {
            for (uint32_t y = 0; y < j->height; ++y)
                memcpy(src + y * j->width, vram + j->offset + ((j->src_y + y) * stride + j->src_x) * 4u,
                       j->width * 4u);
        } else if (j->op == GPU_2D_RGB565) {
            for (uint32_t i = 0; i < j->src_width * j->src_height; ++i)
                src[i] = j->source[2 * i] | ((uint32_t)j->source[2 * i + 1] << 8);
        }
        uint32_t params[] = {j->op, j->width, j->height, j->color, j->src_width, j->src_height};
        if (!dispatch(gpu, gpu->draw, params, sizeof(params), j->width * j->height)) return 0;
        const uint32_t *out = gpu->output.contents;
        for (uint32_t y = 0; y < j->height; ++y)
            memcpy(vram + j->offset + ((j->y + y) * stride + j->x) * 4u,
                   out + y * j->width, j->width * 4u);
        return 1;
    }
}
