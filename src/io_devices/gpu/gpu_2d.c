#include "gpu_2d.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#ifdef LAMP_GPU_METAL
#include "gpu_metal.h"
#elif defined(LAMP_GPU_VULKAN)
#include "gpu_2d_vk.h"
#endif

#define MAX_THREADS 32u
#define PARALLEL_PIXELS 32768u
#define HARDWARE_PIXELS 65536u
typedef struct worker_arg { struct gpu_2d *engine; unsigned index; } worker_arg_t;
struct gpu_2d {
    uint8_t *vram;
    size_t bytes;
    uint32_t width, height;
    unsigned requested, workers, remaining;
    uint64_t generation, hardware_jobs, parallel_jobs;
    int stop, pool_started, hardware_attempted, backend;
    pthread_mutex_t submit, lock;
    pthread_cond_t ready, done;
    pthread_t threads[MAX_THREADS - 1u];
    worker_arg_t args[MAX_THREADS - 1u];
    gpu_2d_job_t job;
#ifdef LAMP_GPU_METAL
    gpu_metal_t *metal;
#elif defined(LAMP_GPU_VULKAN)
    gpu_2d_vk_t *vk;
#endif
};

static void store32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint8_t *pixel(gpu_2d_t *e, const gpu_2d_job_t *j, uint32_t x, uint32_t y) {
    return e->vram + j->offset + ((size_t)y * e->width + x) * 4u;
}
static void rows(gpu_2d_t *e, const gpu_2d_job_t *j, unsigned index, unsigned count) {
    for (uint32_t row = j->height * index / count; row < j->height * (index + 1u) / count; row++) {
        uint8_t *dst = pixel(e, j, j->x, j->y + row);
        if (j->op == GPU_2D_COPY) {
            memmove(dst, pixel(e, j, j->src_x, j->src_y + row), (size_t)j->width * 4u);
            continue;
        }
        for (uint32_t col = 0; col < j->width; col++) {
            uint32_t value = j->color;
            if (j->op == GPU_2D_RGB565) {
                const uint8_t *p = j->source +
                    ((size_t)(row * j->src_height / j->height) * j->src_width +
                     col * j->src_width / j->width) * 2u;
                uint32_t v = p[0] | ((uint32_t)p[1] << 8);
                uint32_t r = v >> 11, g = (v >> 5) & 63u, b = v & 31u;
                value = (((r << 3) | (r >> 2)) << 16) |
                    (((g << 2) | (g >> 4)) << 8) | (b << 3) | (b >> 2);
            }
            store32(dst + (size_t)col * 4u, value);
        }
    }
}
static void *worker(void *opaque) {
    worker_arg_t *a = opaque;
    gpu_2d_t *e = a->engine;
    uint64_t seen = 0;
    pthread_mutex_lock(&e->lock);
    for (;;) {
        while (!e->stop && seen == e->generation) pthread_cond_wait(&e->ready, &e->lock);
        if (e->stop) break;
        seen = e->generation;
        gpu_2d_job_t job = e->job;
        unsigned count = e->workers + 1u;
        pthread_mutex_unlock(&e->lock);
        rows(e, &job, a->index, count);
        pthread_mutex_lock(&e->lock);
        if (--e->remaining == 0u) pthread_cond_signal(&e->done);
    }
    pthread_mutex_unlock(&e->lock);
    return NULL;
}
static void start_pool(gpu_2d_t *e) {
    e->pool_started = 1;
    for (unsigned i = 0; i + 1u < e->requested; i++) {
        e->args[i].engine = e; e->args[i].index = i + 1u;
        if (pthread_create(&e->threads[i], NULL, worker, &e->args[i]) != 0) break;
        e->workers++;
    }
}
static int probe_hardware(gpu_2d_t *e) {
    if (!e->hardware_attempted) {
        e->hardware_attempted = 1;
#ifdef LAMP_GPU_METAL
        e->metal = gpu_metal_create(e->width * e->height);
#elif defined(LAMP_GPU_VULKAN)
        e->vk = gpu_2d_vk_create(e->width * e->height);
#endif
    }
#ifdef LAMP_GPU_METAL
    return e->metal != NULL;
#elif defined(LAMP_GPU_VULKAN)
    return e->vk != NULL;
#else
    return 0;
#endif
}

gpu_2d_t *gpu_2d_create(uint8_t *vram, size_t bytes, uint32_t width,
                       uint32_t height, unsigned threads, const char *backend) {
    if (!vram || !width || !height || width > 640u || height > 480u ||
        bytes < (size_t)width * height * 4u || threads < 1u || threads > MAX_THREADS || !backend)
        return NULL;
    int mode = strcmp(backend, "auto") == 0 ? 0 :
        strcmp(backend, "software") == 0 ? 1 : strcmp(backend, "vulkan") == 0 ? 2 : -1;
#ifdef LAMP_GPU_METAL
    /* Keep the old accelerated 2D selector working on Apple. */
    if (strcmp(backend, "metal") == 0) mode = 2;
#endif
    if (mode < 0) return NULL;
    gpu_2d_t *e = calloc(1, sizeof(*e));
    if (!e) return NULL;
    e->vram = vram; e->bytes = bytes; e->width = width; e->height = height;
    e->requested = threads; e->backend = mode;
    if (pthread_mutex_init(&e->submit, NULL) != 0) goto fail;
    if (pthread_mutex_init(&e->lock, NULL) != 0) goto submit;
    if (pthread_cond_init(&e->ready, NULL) != 0) goto lock;
    if (pthread_cond_init(&e->done, NULL) != 0) goto ready;
    if (mode == 2 && !probe_hardware(e)) {
        gpu_2d_destroy(e);
        return NULL;
    }
    return e;
ready: pthread_cond_destroy(&e->ready);
lock: pthread_mutex_destroy(&e->lock);
submit: pthread_mutex_destroy(&e->submit);
fail: free(e); return NULL;
}
void gpu_2d_destroy(gpu_2d_t *e) {
    if (!e) return;
    pthread_mutex_lock(&e->lock);
    e->stop = 1; pthread_cond_broadcast(&e->ready);
    pthread_mutex_unlock(&e->lock);
    for (unsigned i = 0; i < e->workers; i++) pthread_join(e->threads[i], NULL);
#ifdef LAMP_GPU_METAL
    gpu_metal_destroy(e->metal);
#elif defined(LAMP_GPU_VULKAN)
    gpu_2d_vk_destroy(e->vk);
#endif
    pthread_cond_destroy(&e->done); pthread_cond_destroy(&e->ready);
    pthread_mutex_destroy(&e->lock); pthread_mutex_destroy(&e->submit);
    free(e);
}
int gpu_matrix_available(gpu_2d_t *e) {
#ifdef LAMP_GPU_METAL
    if (!e || e->backend == 1) return 0;
    pthread_mutex_lock(&e->submit);
    int ready = probe_hardware(e);
    pthread_mutex_unlock(&e->submit);
    return ready;
#else
    (void)e;
    return 0;
#endif
}

int gpu_matrix_dispatch(gpu_2d_t *e, uint32_t pipeline, uint32_t m, uint32_t n,
                        uint32_t k, uint32_t invocations, const void *a, const void *b, void *c) {
#ifdef LAMP_GPU_METAL
    if (!e) return 0;
    pthread_mutex_lock(&e->submit);
    int ok = gpu_metal_matrix(e->metal, pipeline, m, n, k, invocations, a, b, c);
    pthread_mutex_unlock(&e->submit);
    return ok;
#else
    (void)e; (void)pipeline; (void)m; (void)n; (void)k; (void)invocations; (void)a; (void)b; (void)c;
    return 0;
#endif
}

int gpu_2d_execute(gpu_2d_t *e, const gpu_2d_job_t *j) {
    if (!e || !j || j->op > GPU_2D_RGB565 || (j->offset & 3u) || j->offset > e->bytes ||
        (size_t)e->width * e->height * 4u > e->bytes - j->offset ||
        !j->width || !j->height || j->x >= e->width || j->y >= e->height ||
        j->width > e->width - j->x || j->height > e->height - j->y) return 0;
    if (j->op == GPU_2D_COPY && (j->src_x >= e->width || j->src_y >= e->height ||
        j->width > e->width - j->src_x || j->height > e->height - j->src_y)) return 0;
    if (j->op == GPU_2D_RGB565 && (!j->source || !j->src_width || !j->src_height ||
        j->src_width > e->width || j->src_height > e->height)) return 0;
    pthread_mutex_lock(&e->submit);
#if defined(LAMP_GPU_METAL) || defined(LAMP_GPU_VULKAN)
    if (e->backend != 1 && (e->backend == 2 || j->width * j->height >= HARDWARE_PIXELS)) {
        int ready = probe_hardware(e);
#ifdef LAMP_GPU_METAL
        int ok = ready && gpu_metal_draw(e->metal, e->vram, e->width, j);
#else
        int ok = ready && gpu_2d_vk_execute(e->vk, e->vram, e->width, j);
#endif
        if (ok) {
            e->hardware_jobs++; pthread_mutex_unlock(&e->submit); return 1;
        }
        /* Failed submissions never publish output into canonical VRAM. */
        if (e->backend == 2) { pthread_mutex_unlock(&e->submit); return 0; }
    }
#endif
    int vertical_overlap = j->op == GPU_2D_COPY &&
        j->y < j->src_y + j->height && j->src_y < j->y + j->height;
    if (vertical_overlap && j->y > j->src_y) {
        for (uint32_t row = j->height; row-- > 0u;)
            memmove(pixel(e, j, j->x, j->y + row), pixel(e, j, j->src_x, j->src_y + row), (size_t)j->width * 4u);
    } else if (!vertical_overlap && j->width * j->height >= PARALLEL_PIXELS && e->requested > 1u) {
        if (!e->pool_started) start_pool(e);
        pthread_mutex_lock(&e->lock);
        e->job = *j; e->remaining = e->workers; e->generation++;
        pthread_cond_broadcast(&e->ready);
        pthread_mutex_unlock(&e->lock);
        rows(e, j, 0, e->workers + 1u);
        pthread_mutex_lock(&e->lock);
        while (e->remaining) pthread_cond_wait(&e->done, &e->lock);
        pthread_mutex_unlock(&e->lock);
        if (e->workers) e->parallel_jobs++;
    } else rows(e, j, 0, 1);
    pthread_mutex_unlock(&e->submit);
    return 1;
}
uint64_t gpu_2d_hardware_jobs(const gpu_2d_t *e) { return e ? e->hardware_jobs : 0; }
uint64_t gpu_2d_parallel_jobs(const gpu_2d_t *e) { return e ? e->parallel_jobs : 0; }
const char *gpu_2d_device_name(const gpu_2d_t *e) {
#ifdef LAMP_GPU_METAL
    if (e && e->metal) return gpu_metal_name(e->metal);
#elif defined(LAMP_GPU_VULKAN)
    if (e && e->vk) return gpu_2d_vk_name(e->vk);
#else
    (void)e;
#endif
    return "software";
}
