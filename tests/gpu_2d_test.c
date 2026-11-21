#include "../src/io_devices/gpu/gpu_2d.h"
#include "../include/lampvm/gpu_matrix.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIDTH 640u
#define HEIGHT 480u
#define FRAME (WIDTH * HEIGHT * 4u)
#define BYTES (FRAME * 2u + 64u)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static uint32_t rng = 0x12345678u;
static uint32_t next(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static void reference(uint8_t *vram, const gpu_2d_job_t *j) {
    uint8_t *snapshot = malloc(FRAME);
    memcpy(snapshot, vram + j->offset, FRAME);
    for (uint32_t y = 0; y < j->height; y++) for (uint32_t x = 0; x < j->width; x++) {
        uint32_t value = j->color;
        if (j->op == GPU_2D_COPY) memcpy(&value, snapshot +
            ((size_t)(j->src_y + y) * WIDTH + j->src_x + x) * 4u, 4);
        if (j->op == GPU_2D_RGB565) {
            const uint8_t *p = j->source + ((size_t)(y * j->src_height / j->height) *
                j->src_width + x * j->src_width / j->width) * 2u;
            uint32_t v = p[0] | ((uint32_t)p[1] << 8);
            uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
            value = ((r * 8 + r / 4) << 16) | ((g * 4 + g / 16) << 8) | (b * 8 + b / 4);
        }
        memcpy(vram + j->offset + ((size_t)(j->y + y) * WIDTH + j->x + x) * 4u, &value, 4);
    }
    free(snapshot);
}
typedef struct submitter { gpu_2d_t *engine; unsigned index; int ok; } submitter_t;
static void *submit(void *opaque) {
    submitter_t *a = opaque;
    gpu_2d_job_t job = {.op = GPU_2D_FILL, .y = a->index * 120u,
        .width = WIDTH, .height = 120, .color = 0x102030u + a->index};
    a->ok = 1;
    for (unsigned i = 0; i < 20; i++) if (!gpu_2d_execute(a->engine, &job)) a->ok = 0;
    return NULL;
}
/* Exercise the full advertised allocation with a signed rectangular-data
 * pattern multiplied by an identity matrix. Exact FP32 results are expected. */
static int matrix_limits(gpu_2d_t *engine) {
    enum { dim = LAMP_GPU_MATRIX_MAX_DIM };
    static float a[dim * dim], identity[dim * dim], c[dim * dim];
    for (unsigned i = 0; i < dim * dim; ++i) a[i] = ((int)(i % 43u) - 21) * 0.25f;
    for (unsigned i = 0; i < dim; ++i) identity[i * dim + i] = 1.f;
    if (!gpu_matrix_available(engine) ||
        !gpu_matrix_dispatch(engine, LAMP_GPU_MATRIX_MATMUL, dim, dim, dim, 0, a, identity, c) ||
        memcmp(a, c, sizeof(c))) return 0;
    return !gpu_matrix_dispatch(engine, LAMP_GPU_MATRIX_ADD, dim + 1, dim, 0, 0, a, identity, c) &&
           !memcmp(a, c, sizeof(c));
}

int main(int argc, char **argv) {
    const char *backend = argc > 1 ? argv[1] : "software";
    unsigned threads = argc > 2 ? (unsigned)atoi(argv[2]) : 4u;
    uint8_t *actual = malloc(BYTES), *expected = malloc(BYTES), *source = malloc(FRAME / 2u);
    CHECK(actual && expected && source);
    for (unsigned i = 0; i < BYTES; i++) actual[i] = expected[i] = (uint8_t)next();
    for (unsigned i = 0; i < FRAME / 2u; i++) source[i] = (uint8_t)next();
    gpu_2d_t *engine = gpu_2d_create(actual, BYTES, WIDTH, HEIGHT, threads, backend);
    int hardware = !strcmp(backend, "metal") || !strcmp(backend, "vulkan");
    if (!engine && hardware) { puts("SKIP: GPU unavailable"); return 77; }
    CHECK(engine);
    if (!strcmp(backend, "metal")) CHECK(matrix_limits(engine));
    if (!strcmp(backend, "software")) CHECK(!gpu_matrix_available(engine));
    for (unsigned i = 0; i < 240u; i++) {
        gpu_2d_job_t job = {.op = i % 3u, .offset = (i & 1u) ? FRAME : 0,
            .color = next(), .source = source, .src_width = 317, .src_height = 239};
        job.width = i % 8u ? 1u + next() % WIDTH : WIDTH;
        job.height = i % 8u ? 1u + next() % HEIGHT : HEIGHT;
        job.x = next() % (WIDTH - job.width + 1u); job.y = next() % (HEIGHT - job.height + 1u);
        job.src_x = next() % (WIDTH - job.width + 1u); job.src_y = next() % (HEIGHT - job.height + 1u);
        CHECK(gpu_2d_execute(engine, &job));
        reference(expected, &job);
        CHECK(!memcmp(actual, expected, BYTES));
    }
    gpu_2d_job_t invalid[] = {
        {.width = 1, .height = 1, .offset = UINT32_MAX},
        {.width = UINT32_MAX, .height = 1}, {.width = 1, .height = 1, .x = WIDTH},
        {.width = 1, .height = 0}, {.width = 1, .height = 1, .offset = 2},
        {.op = GPU_2D_COPY, .width = 1, .height = 1, .src_y = UINT32_MAX},
        {.op = GPU_2D_RGB565, .width = 1, .height = 1},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        CHECK(!gpu_2d_execute(engine, &invalid[i])); CHECK(!memcmp(actual, expected, BYTES));
    }
    pthread_t callers[4]; submitter_t args[4];
    for (unsigned i = 0; i < 4; i++) {
        args[i] = (submitter_t){.engine = engine, .index = i};
        CHECK(pthread_create(&callers[i], NULL, submit, &args[i]) == 0);
    }
    for (unsigned i = 0; i < 4; i++) {
        pthread_join(callers[i], NULL); CHECK(args[i].ok);
        gpu_2d_job_t job = {.op = GPU_2D_FILL, .y = i * 120u, .width = WIDTH,
            .height = 120, .color = 0x102030u + i};
        reference(expected, &job);
    }
    CHECK(!memcmp(actual, expected, BYTES));
    if (hardware) CHECK(gpu_2d_hardware_jobs(engine) == 320u);
    if (!strcmp(backend, "software") && threads > 1) CHECK(gpu_2d_parallel_jobs(engine) > 0u);
    printf("PASS: %s, hardware=%llu, parallel=%llu; 240 differential operations, invalid bounds, 80 concurrent submissions\n",
        gpu_2d_device_name(engine), (unsigned long long)gpu_2d_hardware_jobs(engine),
        (unsigned long long)gpu_2d_parallel_jobs(engine));
    gpu_2d_destroy(engine); free(actual); free(expected); free(source);
    return 0;
}
