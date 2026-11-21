#include <metal_stdlib>
using namespace metal;

struct Draw { uint op, width, height, color, src_width, src_height; };
kernel void draw_2d(device const uint *input [[buffer(0)]],
                    device uint *output [[buffer(2)]],
                    constant Draw &p [[buffer(3)]], uint i [[thread_position_in_grid]]) {
    if (i >= p.width * p.height) return;
    uint value = p.color;
    if (p.op == 1) value = input[i];
    if (p.op == 2) {
        uint x = (i % p.width) * p.src_width / p.width;
        uint y = (i / p.width) * p.src_height / p.height;
        uint rgb = input[y * p.src_width + x];
        uint r = rgb >> 11, g = (rgb >> 5) & 63, b = rgb & 31;
        value = (((r << 3) | (r >> 2)) << 16) |
                (((g << 2) | (g >> 4)) << 8) | (b << 3) | (b >> 2);
    }
    output[i] = value;
}

struct Shape { uint pipeline, m, n, k, count; };
kernel void matrix_f32(device const float *a [[buffer(0)]], device const float *b [[buffer(1)]],
                       device float *c [[buffer(2)]], constant Shape &p [[buffer(3)]],
                       uint i [[thread_position_in_grid]]) {
    if (i >= p.count) return;
    uint row = i / p.n, col = i % p.n;
    switch (p.pipeline) {
    case 1: c[i] = a[i] + b[i]; break;
    case 2: {
        float sum = 0.0f;
        for (uint t = 0; t < p.k; ++t) sum = fma(a[row * p.k + t], b[t * p.n + col], sum);
        c[i] = sum;
        break;
    }
    case 3: c[col * p.m + row] = a[i]; break;
    }
}
