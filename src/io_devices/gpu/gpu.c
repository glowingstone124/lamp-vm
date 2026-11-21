#include "gpu.h"
#include "gpu_2d.h"

#include <stdlib.h>
#include <string.h>

#include "../pcie/pcie.h"
#include "../../interrupt.h"
#include "../../memory.h"
#include "../iommu/iommu_mmio_register.h"
#include "../../../include/lampvm/device_abi.h"

typedef struct gpu_command_slot {
    gpu_command_handler_t handler;
    void *opaque;
    uint32_t capabilities;
} gpu_command_slot_t;

typedef struct gpu_state {
    uint8_t *vram;
    gpu_2d_t *engine_2d;
    uint8_t *firmware_backup;
    PciFunction *pci_function;
    uint32_t status;
    uint32_t scanout_offset;
    uint32_t pending_offset;
    uint32_t damage_x;
    uint32_t damage_y;
    uint32_t damage_w;
    uint32_t damage_h;
    uint32_t submit_seq;
    uint32_t complete_seq;
    uint32_t irq_status;
    uint32_t irq_enable;
    uint32_t cursor_pending_x;
    uint32_t cursor_pending_y;
    uint32_t cursor_pending_ctrl;
    uint32_t cursor_x;
    uint32_t cursor_y;
    uint32_t cursor_ctrl;
    uint32_t rect_x, rect_y, rect_w, rect_h, rect_color;
    uint32_t draw_offset;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t command_opcode;
    uint32_t command_args[LAMP_GPU_COMMAND_ARG_COUNT];
    uint32_t command_result;
    uint32_t extension_caps;
    gpu_command_slot_t command_table[LAMP_GPU_OPCODE_COUNT];
    uint8_t backup_valid;
} gpu_state_t;

static const char *const g_gpu_cursor_shape[LAMP_GPU_CURSOR_HEIGHT] = {
    "X...........",
    "XX..........",
    "XOX.........",
    "XOOX........",
    "XOOOX.......",
    "XOOOOX......",
    "XOOOOOX.....",
    "XOOOOOOX....",
    "XOOOOOOOX...",
    "XOOOOOOOOX..",
    "XOOOOXXXXX..",
    "XOOXOX......",
    "XOX.XOX.....",
    "XX..XOX.....",
    "X....XOX....",
    ".....XOX....",
    ".....XOX....",
    ".....XXX...."
};

static uint32_t gpu_load_le32(const uint8_t *p) {
    return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void gpu_store_le32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

static uint32_t gpu_cursor_shape_pixel(uint32_t x, uint32_t y) {
    const char pixel = g_gpu_cursor_shape[y][x];
    if (pixel == 'X') return 1u;
    if (pixel == 'O') return 2u;
    return 0u;
}

static uint32_t gpu_scanout_pixel(gpu_state_t *gpu, uint32_t offset,
                                  uint32_t x, uint32_t y) {
    const size_t pixel = (size_t)y * FB_WIDTH + x;
    return gpu_load_le32(&gpu->vram[offset + pixel * FB_BPP]);
}

/* Caller holds every framebuffer row touched by the cursor. */
static void gpu_cursor_restore_unlocked(VM *vm, gpu_state_t *gpu,
                                        uint32_t scanout_offset,
                                        uint32_t cursor_x, uint32_t cursor_y,
                                        uint32_t cursor_ctrl) {
    if ((cursor_ctrl & LAMP_GPU_CURSOR_VISIBLE) == 0u) {
        return;
    }
    for (uint32_t y = 0u; y < LAMP_GPU_CURSOR_HEIGHT; y++) {
        const uint32_t py = cursor_y + y;
        if (py >= FB_HEIGHT) break;
        for (uint32_t x = 0u; x < LAMP_GPU_CURSOR_WIDTH; x++) {
            const uint32_t px = cursor_x + x;
            if (px >= FB_WIDTH) break;
            if (gpu_cursor_shape_pixel(x, y) == 0u) continue;
            vm->fb[(size_t)py * FB_WIDTH + px] =
                gpu_scanout_pixel(gpu, scanout_offset, px, py);
        }
    }
}

/* Caller holds every framebuffer row touched by the cursor. */
static void gpu_cursor_draw_unlocked(VM *vm,
                                     uint32_t cursor_x, uint32_t cursor_y,
                                     uint32_t cursor_ctrl) {
    const uint32_t fill =
        ((cursor_ctrl & LAMP_GPU_CURSOR_BUTTONS_MASK) >>
         LAMP_GPU_CURSOR_BUTTONS_SHIFT) & 1u
            ? 0x0038BDF8u : 0x00F8FAFCu;
    if ((cursor_ctrl & LAMP_GPU_CURSOR_VISIBLE) == 0u) {
        return;
    }
    for (uint32_t y = 0u; y < LAMP_GPU_CURSOR_HEIGHT; y++) {
        const uint32_t py = cursor_y + y;
        if (py >= FB_HEIGHT) break;
        for (uint32_t x = 0u; x < LAMP_GPU_CURSOR_WIDTH; x++) {
            const uint32_t px = cursor_x + x;
            const uint32_t shape = gpu_cursor_shape_pixel(x, y);
            if (px >= FB_WIDTH) break;
            if (shape == 0u) continue;
            vm->fb[(size_t)py * FB_WIDTH + px] =
                shape == 1u ? 0x00030A10u : fill;
        }
    }
}

static void gpu_cursor_redraw(VM *vm, gpu_state_t *gpu) {
    uint32_t y0;
    uint32_t y1;
    if ((gpu->cursor_ctrl & LAMP_GPU_CURSOR_VISIBLE) == 0u ||
        gpu->cursor_y >= FB_HEIGHT) {
        return;
    }
    y0 = gpu->cursor_y;
    y1 = y0 + LAMP_GPU_CURSOR_HEIGHT;
    if (y1 > FB_HEIGHT) y1 = FB_HEIGHT;
    for (uint32_t row = y0; row < y1; row++) vm_fb_row_lock(vm, row);
    gpu_cursor_draw_unlocked(vm, gpu->cursor_x, gpu->cursor_y,
                             gpu->cursor_ctrl);
    for (uint32_t row = y0; row < y1; row++) {
        vm_fb_mark_row_dirty(vm, row);
        vm_fb_row_unlock(vm, row);
    }
}

static void gpu_cursor_apply(VM *vm, gpu_state_t *gpu) {
    const uint32_t old_x = gpu->cursor_x;
    const uint32_t old_y = gpu->cursor_y;
    const uint32_t old_ctrl = gpu->cursor_ctrl;
    const uint32_t new_x = gpu->cursor_pending_x < FB_WIDTH ?
        gpu->cursor_pending_x : FB_WIDTH - 1u;
    const uint32_t new_y = gpu->cursor_pending_y < FB_HEIGHT ?
        gpu->cursor_pending_y : FB_HEIGHT - 1u;
    const uint32_t new_ctrl = gpu->cursor_pending_ctrl &
        (LAMP_GPU_CURSOR_VISIBLE | LAMP_GPU_CURSOR_BUTTONS_MASK);
    uint32_t y0 = FB_HEIGHT;
    uint32_t y1 = 0u;

    if ((old_ctrl & LAMP_GPU_CURSOR_VISIBLE) != 0u && old_y < FB_HEIGHT) {
        y0 = old_y;
        y1 = old_y + LAMP_GPU_CURSOR_HEIGHT;
        if (y1 > FB_HEIGHT) y1 = FB_HEIGHT;
    }
    if ((new_ctrl & LAMP_GPU_CURSOR_VISIBLE) != 0u && new_y < FB_HEIGHT) {
        uint32_t new_y1 = new_y + LAMP_GPU_CURSOR_HEIGHT;
        if (new_y < y0) y0 = new_y;
        if (new_y1 > FB_HEIGHT) new_y1 = FB_HEIGHT;
        if (new_y1 > y1) y1 = new_y1;
    }

    if ((gpu->status & LAMP_GPU_STATUS_ENABLED) != 0u && y0 < y1) {
        for (uint32_t row = y0; row < y1; row++) vm_fb_row_lock(vm, row);
        gpu_cursor_restore_unlocked(vm, gpu, gpu->scanout_offset,
                                    old_x, old_y, old_ctrl);
        gpu_cursor_draw_unlocked(vm, new_x, new_y, new_ctrl);
        for (uint32_t row = y0; row < y1; row++) {
            vm_fb_mark_row_dirty(vm, row);
            vm_fb_row_unlock(vm, row);
        }
    }
    gpu->cursor_x = new_x;
    gpu->cursor_y = new_y;
    gpu->cursor_ctrl = new_ctrl;
}

static int gpu_scanout_valid(uint32_t offset) {
    const uint32_t scanout_bytes = FB_WIDTH * FB_HEIGHT * FB_BPP;
    return (offset & 3u) == 0u && offset <= LAMP_GPU_VRAM_SIZE &&
           scanout_bytes <= LAMP_GPU_VRAM_SIZE - offset;
}

static int gpu_2d_rect_valid(uint32_t x, uint32_t y,
                             uint32_t width, uint32_t height) {
    return width != 0u && height != 0u && x < FB_WIDTH && y < FB_HEIGHT &&
           width <= FB_WIDTH - x && height <= FB_HEIGHT - y;
}

static uint8_t *gpu_2d_pixel(gpu_state_t *gpu, uint32_t offset,
                             uint32_t x, uint32_t y) {
    return &gpu->vram[offset + ((size_t)y * FB_WIDTH + x) * FB_BPP];
}

static void gpu_copy_scanout_row(VM *vm, gpu_state_t *gpu, uint32_t offset,
                                 uint32_t row, uint32_t x, uint32_t w);

static void gpu_2d_sync_scanout(VM *vm, gpu_state_t *gpu,
                                uint32_t x, uint32_t y,
                                uint32_t width, uint32_t height) {
    if ((gpu->status & LAMP_GPU_STATUS_ENABLED) == 0u ||
        gpu->draw_offset != gpu->scanout_offset) {
        return;
    }
    for (uint32_t row = y; row < y + height; row++) {
        vm_fb_row_lock(vm, row);
        gpu_copy_scanout_row(vm, gpu, gpu->scanout_offset, row, x, width);
        vm_fb_mark_row_dirty(vm, row);
        vm_fb_row_unlock(vm, row);
    }
    gpu_cursor_redraw(vm, gpu);
}

static int gpu_2d_ready(gpu_state_t *gpu) {
    return (gpu->status & LAMP_GPU_STATUS_ENABLED) != 0u &&
           gpu_scanout_valid(gpu->draw_offset);
}

static int gpu_2d_fill_rect(VM *vm, gpu_state_t *gpu) {
    if (!gpu_2d_ready(gpu) ||
        !gpu_2d_rect_valid(gpu->rect_x, gpu->rect_y,
                           gpu->rect_w, gpu->rect_h)) {
        return 0;
    }
    const gpu_2d_job_t job = {.op = GPU_2D_FILL, .offset = gpu->draw_offset,
        .x = gpu->rect_x, .y = gpu->rect_y, .width = gpu->rect_w,
        .height = gpu->rect_h, .color = gpu->rect_color};
    if (!gpu_2d_execute(gpu->engine_2d, &job)) return -1;
    gpu_2d_sync_scanout(vm, gpu, gpu->rect_x, gpu->rect_y,
                        gpu->rect_w, gpu->rect_h);
    return 1;
}

static int gpu_2d_copy_rect(VM *vm, gpu_state_t *gpu) {
    if (!gpu_2d_ready(gpu) ||
        !gpu_2d_rect_valid(gpu->src_x, gpu->src_y,
                           gpu->rect_w, gpu->rect_h) ||
        !gpu_2d_rect_valid(gpu->rect_x, gpu->rect_y,
                           gpu->rect_w, gpu->rect_h)) {
        return 0;
    }

    const gpu_2d_job_t job = {.op = GPU_2D_COPY, .offset = gpu->draw_offset,
        .x = gpu->rect_x, .y = gpu->rect_y, .width = gpu->rect_w,
        .height = gpu->rect_h, .src_x = gpu->src_x, .src_y = gpu->src_y};
    if (!gpu_2d_execute(gpu->engine_2d, &job)) return -1;
    gpu_2d_sync_scanout(vm, gpu, gpu->rect_x, gpu->rect_y,
                        gpu->rect_w, gpu->rect_h);
    return 1;
}

static int gpu_2d_draw_line(VM *vm, gpu_state_t *gpu) {
    if (!gpu_2d_ready(gpu) || gpu->rect_x >= FB_WIDTH ||
        gpu->src_x >= FB_WIDTH || gpu->rect_y >= FB_HEIGHT ||
        gpu->src_y >= FB_HEIGHT) {
        return 0;
    }
    int32_t x0 = (int32_t)gpu->rect_x;
    int32_t y0 = (int32_t)gpu->rect_y;
    const int32_t x1 = (int32_t)gpu->src_x;
    const int32_t y1 = (int32_t)gpu->src_y;
    const uint32_t min_x = gpu->rect_x < gpu->src_x ? gpu->rect_x : gpu->src_x;
    const uint32_t min_y = gpu->rect_y < gpu->src_y ? gpu->rect_y : gpu->src_y;
    const uint32_t max_x = gpu->rect_x > gpu->src_x ? gpu->rect_x : gpu->src_x;
    const uint32_t max_y = gpu->rect_y > gpu->src_y ? gpu->rect_y : gpu->src_y;
    const int32_t dx = x0 < x1 ? x1 - x0 : x0 - x1;
    const int32_t sx = x0 < x1 ? 1 : -1;
    const int32_t dy_abs = y0 < y1 ? y1 - y0 : y0 - y1;
    const int32_t dy = -dy_abs;
    const int32_t sy = y0 < y1 ? 1 : -1;
    int32_t error = dx + dy;

    for (;;) {
        gpu_store_le32(gpu_2d_pixel(gpu, gpu->draw_offset,
                                    (uint32_t)x0, (uint32_t)y0),
                       gpu->rect_color);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        const int32_t twice_error = error * 2;
        if (twice_error >= dy) {
            error += dy;
            x0 += sx;
        }
        if (twice_error <= dx) {
            error += dx;
            y0 += sy;
        }
    }
    gpu_2d_sync_scanout(vm, gpu, min_x, min_y,
                        max_x - min_x + 1u, max_y - min_y + 1u);
    return 1;
}

static void gpu_raise_irq(VM *vm, gpu_state_t *gpu, uint32_t bits) {
    gpu->irq_status |= bits;
    if ((gpu->irq_enable & bits) != 0u && gpu->pci_function) {
        pci_notify_irq(vm, gpu->pci_function);
    }
}

static void gpu_restore_firmware(VM *vm, gpu_state_t *gpu) {
    if (!gpu->backup_valid) {
        return;
    }
    for (size_t row = 0; row < FB_HEIGHT; row++) {
        vm_fb_row_lock(vm, row);
    }
    for (size_t row = 0; row < FB_HEIGHT; row++) {
        const size_t row_bytes = (size_t)FB_WIDTH * FB_BPP;
        memcpy((uint8_t *)vm->fb + row * row_bytes,
               gpu->firmware_backup + row * row_bytes, row_bytes);
        vm_fb_mark_row_dirty(vm, row);
    }
    for (size_t row = 0; row < FB_HEIGHT; row++) {
        vm_fb_row_unlock(vm, row);
    }
}

static void gpu_copy_scanout_row(VM *vm, gpu_state_t *gpu, uint32_t offset,
                                 uint32_t row, uint32_t x, uint32_t w) {
    const size_t src_pixel = (size_t)row * FB_WIDTH + x;
    const size_t dst_pixel = src_pixel;
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (uint32_t col = 0u; col < w; col++) {
        vm->fb[dst_pixel + col] = gpu_load_le32(
            &gpu->vram[offset + (src_pixel + col) * FB_BPP]);
    }
#else
    memcpy(&vm->fb[dst_pixel], &gpu->vram[offset + src_pixel * FB_BPP],
           (size_t)w * FB_BPP);
#endif
}

static int gpu_present(VM *vm, gpu_state_t *gpu, uint32_t offset, int full_frame) {
    uint32_t x = full_frame ? 0u : gpu->damage_x;
    uint32_t y = full_frame ? 0u : gpu->damage_y;
    uint32_t w = full_frame ? FB_WIDTH : gpu->damage_w;
    uint32_t h = full_frame ? FB_HEIGHT : gpu->damage_h;

    if (!gpu_scanout_valid(offset)) {
        gpu->status |= LAMP_GPU_STATUS_BAD_SCANOUT;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_ERROR);
        return 0;
    }
    if (w == 0u || h == 0u) {
        x = 0u;
        y = 0u;
        w = FB_WIDTH;
        h = FB_HEIGHT;
    }
    if (x >= FB_WIDTH || y >= FB_HEIGHT || w > FB_WIDTH - x || h > FB_HEIGHT - y) {
        gpu->status |= LAMP_GPU_STATUS_BAD_COMMAND;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_ERROR);
        return 0;
    }

    if (full_frame) {
        /* Lock ordering matches SDL/VNC row traversal. Holding the complete
         * set makes a page flip indivisible to all scanout consumers. */
        for (uint32_t row = 0u; row < FB_HEIGHT; row++) {
            vm_fb_row_lock(vm, row);
        }
        for (uint32_t row = 0u; row < FB_HEIGHT; row++) {
            gpu_copy_scanout_row(vm, gpu, offset, row, 0u, FB_WIDTH);
            vm_fb_mark_row_dirty(vm, row);
        }
        gpu_cursor_draw_unlocked(vm, gpu->cursor_x, gpu->cursor_y,
                                 gpu->cursor_ctrl);
        for (uint32_t row = 0u; row < FB_HEIGHT; row++) {
            vm_fb_row_unlock(vm, row);
        }
    } else {
        for (uint32_t row = y; row < y + h; row++) {
            vm_fb_row_lock(vm, row);
            gpu_copy_scanout_row(vm, gpu, offset, row, x, w);
            vm_fb_mark_row_dirty(vm, row);
            vm_fb_row_unlock(vm, row);
        }
        gpu_cursor_redraw(vm, gpu);
    }
    gpu->status &= ~(LAMP_GPU_STATUS_BAD_COMMAND | LAMP_GPU_STATUS_BAD_SCANOUT);
    return 1;
}

static int gpu_register_command(gpu_state_t *gpu, uint32_t opcode,
                                uint32_t capabilities,
                                gpu_command_handler_t handler, void *opaque) {
    gpu_command_slot_t *slot;
    if (!gpu || opcode >= LAMP_GPU_OPCODE_COUNT || !handler) {
        return -1;
    }
    slot = &gpu->command_table[opcode];
    if (slot->handler) {
        return -1;
    }
    slot->capabilities = capabilities;
    slot->opaque = opaque;
    slot->handler = handler;
    gpu->extension_caps |= capabilities;
    return 0;
}

static uint32_t gpu_cmd_nop(const gpu_command_context_t *context,
                            void *opaque) {
    (void)context;
    (void)opaque;
    return LAMP_GPU_CMD_RESULT_OK;
}

static uint32_t gpu_cmd_2d_fill(const gpu_command_context_t *context,
                                void *opaque) {
    gpu_state_t *gpu = (gpu_state_t *)opaque;
    gpu->draw_offset = context->args[0];
    gpu->rect_x = context->args[1];
    gpu->rect_y = context->args[2];
    gpu->rect_w = context->args[3];
    gpu->rect_h = context->args[4];
    gpu->rect_color = context->args[5];
    const int result = gpu_2d_fill_rect(context->vm, gpu);
    return result > 0 ? LAMP_GPU_CMD_RESULT_OK : result == 0 ?
        LAMP_GPU_CMD_RESULT_BAD_ARGS : LAMP_GPU_CMD_RESULT_BACKEND_ERROR;
}

static uint32_t gpu_cmd_2d_copy(const gpu_command_context_t *context,
                                void *opaque) {
    gpu_state_t *gpu = (gpu_state_t *)opaque;
    gpu->draw_offset = context->args[0];
    gpu->src_x = context->args[1];
    gpu->src_y = context->args[2];
    gpu->rect_x = context->args[3];
    gpu->rect_y = context->args[4];
    gpu->rect_w = context->args[5];
    gpu->rect_h = context->args[6];
    const int result = gpu_2d_copy_rect(context->vm, gpu);
    return result > 0 ? LAMP_GPU_CMD_RESULT_OK : result == 0 ?
        LAMP_GPU_CMD_RESULT_BAD_ARGS : LAMP_GPU_CMD_RESULT_BACKEND_ERROR;
}

static uint32_t gpu_cmd_2d_line(const gpu_command_context_t *context,
                                void *opaque) {
    gpu_state_t *gpu = (gpu_state_t *)opaque;
    gpu->draw_offset = context->args[0];
    gpu->rect_x = context->args[1];
    gpu->rect_y = context->args[2];
    gpu->src_x = context->args[3];
    gpu->src_y = context->args[4];
    gpu->rect_color = context->args[5];
    return gpu_2d_draw_line(context->vm, gpu) ?
        LAMP_GPU_CMD_RESULT_OK : LAMP_GPU_CMD_RESULT_BAD_ARGS;
}

static uint32_t gpu_cmd_rgb565_blit(const gpu_command_context_t *context, void *opaque) {
    gpu_state_t *gpu = opaque;
    VM *vm = context->vm;
    const uint32_t *a = context->args;
    uint32_t offset = a[0], x = a[1], y = a[2], w = a[3], h = a[4];
    uint32_t sw = a[6], sh = a[7];
    uint64_t pa;
    if (!gpu_scanout_valid(offset) || !w || !h || x >= FB_WIDTH || y >= FB_HEIGHT ||
        w > FB_WIDTH - x || h > FB_HEIGHT - y || !sw || !sh || sw > FB_WIDTH || sh > FB_HEIGHT)
        return LAMP_GPU_CMD_RESULT_BAD_ARGS;
    uint32_t bytes = sw * sh * 2u;
    if (!vm_iommu_translate_dma_ex(vm, IOMMU_DEV_GPU, a[5], bytes, IOMMU_DMA_READ, &pa) ||
        pa >= vm->memory_size || bytes > vm->memory_size - pa)
        return LAMP_GPU_CMD_RESULT_BAD_ARGS;
    const gpu_2d_job_t job = {.op = GPU_2D_RGB565, .offset = offset,
        .x = x, .y = y, .width = w, .height = h,
        .source = vm->memory + (size_t)pa, .src_width = sw, .src_height = sh};
    if (!gpu_2d_execute(gpu->engine_2d, &job)) return LAMP_GPU_CMD_RESULT_BACKEND_ERROR;
    /* A live client update is indivisible to scanout readers. Back-buffer
     * rendering remains invisible until the compositor submits its page flip. */
    if ((gpu->status & LAMP_GPU_STATUS_ENABLED) && offset == gpu->scanout_offset)
        (void)gpu_present(vm, gpu, offset, 1);
    return LAMP_GPU_CMD_RESULT_OK;
}

static uint32_t gpu_cmd_matrix(const gpu_command_context_t *ctx, void *opaque) {
    gpu_state_t *gpu = opaque;
    VM *vm = ctx->vm;
    const uint32_t *args = ctx->args;
    uint32_t bytes[3];
    uint8_t *buffers[3] = {NULL};
    if (!(gpu->pci_function->command & PCI_COMMAND_BUS_MASTER) ||
        !lamp_gpu_matrix_sizes(args[0], args[1], args[2], args[3], bytes))
        return LAMP_GPU_CMD_RESULT_BAD_ARGS;

    for (unsigned i = 0; i < 3; ++i) {
        if (!bytes[i]) continue;
        uint32_t iova = args[4 + i];
        uint32_t access = i == 2 ? IOMMU_DMA_WRITE : IOMMU_DMA_READ;
        uint64_t pa;
        if ((iova & 3u) || !vm_iommu_translate_dma_ex(vm, IOMMU_DEV_GPU, iova, bytes[i], access, &pa) ||
            pa >= vm->memory_size || bytes[i] > vm->memory_size - pa)
            return LAMP_GPU_CMD_RESULT_BAD_ARGS;
        buffers[i] = vm->memory + pa;
    }
    if (!gpu_matrix_dispatch(gpu->engine_2d, args[0], args[1], args[2], args[3],
                             args[7], buffers[0], buffers[1], buffers[2]))
        return LAMP_GPU_CMD_RESULT_BACKEND_ERROR;
    vm_ram_mark_written(vm, (uint32_t)(buffers[2] - vm->memory), bytes[2]);
    return LAMP_GPU_CMD_RESULT_OK;
}

static uint32_t gpu_execute_opcode(VM *vm, gpu_state_t *gpu,
                                   uint32_t opcode) {
    gpu_command_context_t context;
    gpu_command_slot_t *slot;
    uint32_t args[LAMP_GPU_COMMAND_ARG_COUNT];
    uint32_t result;

    if (opcode >= LAMP_GPU_OPCODE_COUNT) {
        result = LAMP_GPU_CMD_RESULT_BAD_OPCODE;
    } else {
        slot = &gpu->command_table[opcode];
        if (!slot->handler) {
            result = LAMP_GPU_CMD_RESULT_BAD_OPCODE;
        } else {
            memcpy(args, gpu->command_args, sizeof(args));
            context.vm = vm;
            context.vram = gpu->vram;
            context.vram_size = LAMP_GPU_VRAM_SIZE;
            context.width = FB_WIDTH;
            context.height = FB_HEIGHT;
            context.stride = FB_WIDTH * FB_BPP;
            context.format = LAMP_GPU_FORMAT_XRGB8888;
            context.args = args;
            result = slot->handler(&context, slot->opaque);
            if (result > LAMP_GPU_CMD_RESULT_BACKEND_ERROR) {
                result = LAMP_GPU_CMD_RESULT_BACKEND_ERROR;
            }
        }
    }

    gpu->command_result = result;
    /* Compute failures complete synchronously. A display error interrupt
     * would make the guest detach a still-healthy scanout. */
    if (opcode == LAMP_GPU_OPCODE_MATRIX_DISPATCH && gpu->command_table[opcode].handler)
        return result;
    if (result == LAMP_GPU_CMD_RESULT_OK) {
        gpu->status &= ~LAMP_GPU_STATUS_BAD_COMMAND;
    } else {
        gpu->status |= LAMP_GPU_STATUS_BAD_COMMAND;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_ERROR);
    }
    return result;
}

static void gpu_reset(VM *vm, gpu_state_t *gpu, int restore_firmware) {
    if (restore_firmware) {
        gpu_restore_firmware(vm, gpu);
    }
    gpu->status = LAMP_GPU_STATUS_READY;
    gpu->scanout_offset = 0u;
    gpu->pending_offset = 0u;
    gpu->damage_x = 0u;
    gpu->damage_y = 0u;
    gpu->damage_w = FB_WIDTH;
    gpu->damage_h = FB_HEIGHT;
    gpu->submit_seq = 0u;
    gpu->complete_seq = 0u;
    gpu->irq_status = 0u;
    gpu->irq_enable = 0u;
    gpu->cursor_pending_x = 0u;
    gpu->cursor_pending_y = 0u;
    gpu->cursor_pending_ctrl = 0u;
    gpu->cursor_x = 0u;
    gpu->cursor_y = 0u;
    gpu->cursor_ctrl = 0u;
    gpu->rect_x = gpu->rect_y = gpu->rect_w = gpu->rect_h = gpu->rect_color = 0u;
    gpu->draw_offset = 0u;
    gpu->src_x = 0u;
    gpu->src_y = 0u;
    gpu->command_opcode = LAMP_GPU_OPCODE_NOP;
    memset(gpu->command_args, 0, sizeof(gpu->command_args));
    gpu->command_result = LAMP_GPU_CMD_RESULT_OK;
}

typedef int (*gpu_legacy_handler_t)(VM *vm, gpu_state_t *gpu);

static int gpu_legacy_enable(VM *vm, gpu_state_t *gpu) {
    if (!gpu->backup_valid) {
        for (size_t row = 0; row < FB_HEIGHT; row++) {
            const size_t row_bytes = (size_t)FB_WIDTH * FB_BPP;
            vm_fb_row_lock(vm, row);
            memcpy(gpu->firmware_backup + row * row_bytes,
                   (const uint8_t *)vm->fb + row * row_bytes, row_bytes);
            vm_fb_row_unlock(vm, row);
        }
        gpu->backup_valid = 1u;
    }
    gpu->status |= LAMP_GPU_STATUS_ENABLED;
    return 1;
}

static int gpu_legacy_disable(VM *vm, gpu_state_t *gpu) {
    gpu_restore_firmware(vm, gpu);
    gpu->status &= ~LAMP_GPU_STATUS_ENABLED;
    return 1;
}

static int gpu_legacy_flush(VM *vm, gpu_state_t *gpu) {
    gpu->submit_seq++;
    if (gpu_present(vm, gpu, gpu->scanout_offset, 0)) {
        gpu->complete_seq = gpu->submit_seq;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_FLUSH_COMPLETE);
    }
    return 1;
}

static int gpu_legacy_page_flip(VM *vm, gpu_state_t *gpu) {
    gpu->submit_seq++;
    if (gpu_present(vm, gpu, gpu->pending_offset, 1)) {
        gpu->scanout_offset = gpu->pending_offset;
        gpu->complete_seq = gpu->submit_seq;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_FLIP_COMPLETE);
    }
    return 1;
}

static int gpu_legacy_reset(VM *vm, gpu_state_t *gpu) {
    gpu_reset(vm, gpu, 1);
    return 1;
}

static int gpu_legacy_cursor(VM *vm, gpu_state_t *gpu) {
    gpu_cursor_apply(vm, gpu);
    return 1;
}

static int gpu_legacy_fill(VM *vm, gpu_state_t *gpu) {
    gpu->command_args[0] = gpu->draw_offset;
    gpu->command_args[1] = gpu->rect_x;
    gpu->command_args[2] = gpu->rect_y;
    gpu->command_args[3] = gpu->rect_w;
    gpu->command_args[4] = gpu->rect_h;
    gpu->command_args[5] = gpu->rect_color;
    (void)gpu_execute_opcode(vm, gpu, LAMP_GPU_OPCODE_2D_FILL_RECT);
    return 1;
}

static int gpu_legacy_copy(VM *vm, gpu_state_t *gpu) {
    gpu->command_args[0] = gpu->draw_offset;
    gpu->command_args[1] = gpu->src_x;
    gpu->command_args[2] = gpu->src_y;
    gpu->command_args[3] = gpu->rect_x;
    gpu->command_args[4] = gpu->rect_y;
    gpu->command_args[5] = gpu->rect_w;
    gpu->command_args[6] = gpu->rect_h;
    (void)gpu_execute_opcode(vm, gpu, LAMP_GPU_OPCODE_2D_COPY_RECT);
    return 1;
}

static int gpu_legacy_line(VM *vm, gpu_state_t *gpu) {
    gpu->command_args[0] = gpu->draw_offset;
    gpu->command_args[1] = gpu->rect_x;
    gpu->command_args[2] = gpu->rect_y;
    gpu->command_args[3] = gpu->src_x;
    gpu->command_args[4] = gpu->src_y;
    gpu->command_args[5] = gpu->rect_color;
    (void)gpu_execute_opcode(vm, gpu, LAMP_GPU_OPCODE_2D_DRAW_LINE);
    return 1;
}

/* Legacy bit positions map directly to handlers. The short order array keeps
 * historical combined-command ordering while every handler lookup is O(1). */
static const gpu_legacy_handler_t g_gpu_legacy_commands[32] = {
    [0] = gpu_legacy_enable,
    [1] = gpu_legacy_disable,
    [2] = gpu_legacy_flush,
    [3] = gpu_legacy_page_flip,
    [4] = gpu_legacy_reset,
    [5] = gpu_legacy_cursor,
    [6] = gpu_legacy_fill,
    [7] = gpu_legacy_copy,
    [8] = gpu_legacy_line
};

static const uint8_t g_gpu_legacy_order[] = {1u, 0u, 3u, 2u, 5u, 6u, 7u, 8u};

static void gpu_command(VM *vm, gpu_state_t *gpu, uint32_t command) {
    const uint32_t known = LAMP_GPU_CMD_ENABLE | LAMP_GPU_CMD_DISABLE |
        LAMP_GPU_CMD_FLUSH | LAMP_GPU_CMD_PAGE_FLIP | LAMP_GPU_CMD_RESET |
        LAMP_GPU_CMD_CURSOR_UPDATE | LAMP_GPU_CMD_FILL_RECT |
        LAMP_GPU_CMD_COPY_RECT | LAMP_GPU_CMD_DRAW_LINE;
    const uint32_t operations = command &
        (LAMP_GPU_CMD_FILL_RECT | LAMP_GPU_CMD_COPY_RECT |
         LAMP_GPU_CMD_DRAW_LINE);
    int invalid = (command & ~known) != 0u ||
                  (operations != 0u && (operations & (operations - 1u)) != 0u);

    if ((command & LAMP_GPU_CMD_RESET) != 0u) {
        (void)g_gpu_legacy_commands[4](vm, gpu);
        return;
    }
    /* PAGE_FLIP historically takes precedence when both publication bits are
     * present in one legacy write. */
    if ((command & LAMP_GPU_CMD_PAGE_FLIP) != 0u) {
        command &= ~LAMP_GPU_CMD_FLUSH;
    }
    if (invalid) {
        command &= ~(LAMP_GPU_CMD_FILL_RECT | LAMP_GPU_CMD_COPY_RECT |
                     LAMP_GPU_CMD_DRAW_LINE);
    }
    for (size_t i = 0u; i < sizeof(g_gpu_legacy_order); i++) {
        const uint32_t bit_index = g_gpu_legacy_order[i];
        if ((command & (1u << bit_index)) != 0u &&
            !g_gpu_legacy_commands[bit_index](vm, gpu)) {
            invalid = 1;
        }
    }
    if (invalid) {
        gpu->status |= LAMP_GPU_STATUS_BAD_COMMAND;
        gpu_raise_irq(vm, gpu, LAMP_GPU_IRQ_ERROR);
    }
}

static uint32_t gpu_reg_read(gpu_state_t *gpu, uint32_t offset) {
    if (offset >= LAMP_GPU_REG_CMD_ARG0 &&
        offset <= LAMP_GPU_REG_CMD_ARG7 && (offset & 3u) == 0u) {
        return gpu->command_args[(offset - LAMP_GPU_REG_CMD_ARG0) / 4u];
    }
    switch (offset) {
        case LAMP_GPU_REG_MAGIC: return LAMP_GPU_MAGIC;
        case LAMP_GPU_REG_VERSION: return LAMP_GPU_VERSION;
        case LAMP_GPU_REG_CAPS:
            return LAMP_GPU_CAP_DAMAGE | LAMP_GPU_CAP_PAGE_FLIP |
                   LAMP_GPU_CAP_MSI | LAMP_GPU_CAP_SHADOW_SCANOUT |
                   LAMP_GPU_CAP_CURSOR | LAMP_GPU_CAP_2D_FILL |
                   LAMP_GPU_CAP_2D_COPY | LAMP_GPU_CAP_2D_LINE |
                   LAMP_GPU_CAP_COMMAND_TABLE | gpu->extension_caps;
        case LAMP_GPU_REG_STATUS: return gpu->status;
        case LAMP_GPU_REG_WIDTH: return FB_WIDTH;
        case LAMP_GPU_REG_HEIGHT: return FB_HEIGHT;
        case LAMP_GPU_REG_STRIDE: return FB_WIDTH * FB_BPP;
        case LAMP_GPU_REG_FORMAT: return LAMP_GPU_FORMAT_XRGB8888;
        case LAMP_GPU_REG_VRAM_SIZE: return LAMP_GPU_VRAM_SIZE;
        case LAMP_GPU_REG_SCANOUT_OFFSET: return gpu->scanout_offset;
        case LAMP_GPU_REG_PENDING_OFFSET: return gpu->pending_offset;
        case LAMP_GPU_REG_DAMAGE_X: return gpu->damage_x;
        case LAMP_GPU_REG_DAMAGE_Y: return gpu->damage_y;
        case LAMP_GPU_REG_DAMAGE_W: return gpu->damage_w;
        case LAMP_GPU_REG_DAMAGE_H: return gpu->damage_h;
        case LAMP_GPU_REG_SUBMIT_SEQ: return gpu->submit_seq;
        case LAMP_GPU_REG_COMPLETE_SEQ: return gpu->complete_seq;
        case LAMP_GPU_REG_IRQ_STATUS: return gpu->irq_status;
        case LAMP_GPU_REG_IRQ_ENABLE: return gpu->irq_enable;
        case LAMP_GPU_REG_CURSOR_X: return gpu->cursor_pending_x;
        case LAMP_GPU_REG_CURSOR_Y: return gpu->cursor_pending_y;
        case LAMP_GPU_REG_CURSOR_CTRL: return gpu->cursor_pending_ctrl;
        case LAMP_GPU_REG_RECT_X: return gpu->rect_x;
        case LAMP_GPU_REG_RECT_Y: return gpu->rect_y;
        case LAMP_GPU_REG_RECT_W: return gpu->rect_w;
        case LAMP_GPU_REG_RECT_H: return gpu->rect_h;
        case LAMP_GPU_REG_RECT_COLOR: return gpu->rect_color;
        case LAMP_GPU_REG_2D_DST_OFFSET: return gpu->draw_offset;
        case LAMP_GPU_REG_2D_SRC_X: return gpu->src_x;
        case LAMP_GPU_REG_2D_SRC_Y: return gpu->src_y;
        case LAMP_GPU_REG_CMD_OPCODE: return gpu->command_opcode;
        case LAMP_GPU_REG_CMD_RESULT: return gpu->command_result;
        default: return 0u;
    }
}

static void gpu_reg_write(VM *vm, gpu_state_t *gpu, uint32_t offset, uint32_t value) {
    if (offset >= LAMP_GPU_REG_CMD_ARG0 &&
        offset <= LAMP_GPU_REG_CMD_ARG7 && (offset & 3u) == 0u) {
        gpu->command_args[(offset - LAMP_GPU_REG_CMD_ARG0) / 4u] = value;
        return;
    }
    switch (offset) {
        case LAMP_GPU_REG_PENDING_OFFSET: gpu->pending_offset = value; break;
        case LAMP_GPU_REG_DAMAGE_X: gpu->damage_x = value; break;
        case LAMP_GPU_REG_DAMAGE_Y: gpu->damage_y = value; break;
        case LAMP_GPU_REG_DAMAGE_W: gpu->damage_w = value; break;
        case LAMP_GPU_REG_DAMAGE_H: gpu->damage_h = value; break;
        case LAMP_GPU_REG_CURSOR_X: gpu->cursor_pending_x = value; break;
        case LAMP_GPU_REG_CURSOR_Y: gpu->cursor_pending_y = value; break;
        case LAMP_GPU_REG_CURSOR_CTRL: gpu->cursor_pending_ctrl = value; break;
        case LAMP_GPU_REG_RECT_X: gpu->rect_x = value; break;
        case LAMP_GPU_REG_RECT_Y: gpu->rect_y = value; break;
        case LAMP_GPU_REG_RECT_W: gpu->rect_w = value; break;
        case LAMP_GPU_REG_RECT_H: gpu->rect_h = value; break;
        case LAMP_GPU_REG_RECT_COLOR: gpu->rect_color = value; break;
        case LAMP_GPU_REG_2D_DST_OFFSET: gpu->draw_offset = value; break;
        case LAMP_GPU_REG_2D_SRC_X: gpu->src_x = value; break;
        case LAMP_GPU_REG_2D_SRC_Y: gpu->src_y = value; break;
        case LAMP_GPU_REG_COMMAND: gpu_command(vm, gpu, value); break;
        case LAMP_GPU_REG_CMD_OPCODE: gpu->command_opcode = value; break;
        case LAMP_GPU_REG_CMD_SUBMIT:
            if (value != 0u) {
                (void)gpu_execute_opcode(vm, gpu, gpu->command_opcode);
            }
            break;
        case LAMP_GPU_REG_IRQ_ENABLE: gpu->irq_enable = value &
            (LAMP_GPU_IRQ_FLUSH_COMPLETE | LAMP_GPU_IRQ_FLIP_COMPLETE | LAMP_GPU_IRQ_ERROR); break;
        case LAMP_GPU_REG_IRQ_ACK:
            gpu->irq_status &= ~value;
            if (gpu->pci_function && gpu->irq_status == 0u) {
                gpu->pci_function->status &= (uint16_t)~PCI_STATUS_INTX;
            }
            break;
        default: break;
    }
}

static uint32_t gpu_bar_read32(VM *vm, PciFunction *function,
                               uint32_t bar_index, uint32_t offset) {
    gpu_state_t *gpu = (gpu_state_t *)function->cookie;
    (void)vm;
    if (!gpu) {
        return 0xFFFFFFFFu;
    }
    if (bar_index == 0u) {
        return gpu_reg_read(gpu, offset);
    }
    if (bar_index == 1u && offset <= LAMP_GPU_VRAM_SIZE - 4u) {
        return gpu_load_le32(&gpu->vram[offset]);
    }
    return 0u;
}

static void gpu_bar_write32(VM *vm, PciFunction *function,
                            uint32_t bar_index, uint32_t offset, uint32_t value) {
    gpu_state_t *gpu = (gpu_state_t *)function->cookie;
    if (!gpu) {
        return;
    }
    if (bar_index == 0u) {
        gpu_reg_write(vm, gpu, offset, value);
    } else if (bar_index == 1u && offset <= LAMP_GPU_VRAM_SIZE - 4u) {
        gpu_store_le32(&gpu->vram[offset], value);
    }
}

int gpu_device_init(VM *vm) {
    gpu_state_t *gpu;
    PciFunction *function;
    if (!vm || !vm->pcie || vm->gpu) {
        return -1;
    }
    gpu = calloc(1, sizeof(*gpu));
    if (!gpu) {
        return -1;
    }
    gpu->vram = calloc(1, LAMP_GPU_VRAM_SIZE);
    gpu->firmware_backup = malloc(FB_SIZE);
    if (!gpu->vram || !gpu->firmware_backup) {
        free(gpu->firmware_backup);
        free(gpu->vram);
        free(gpu);
        return -1;
    }
    const char *backend = getenv("LAMP_GPU_BACKEND");
#ifdef LAMP_GPU_METAL
    if (!backend) backend = "auto";
#endif
    const char *thread_option = getenv("LAMP_GPU_THREADS");
    unsigned threads = 4u;
    if (thread_option) {
        char *end = NULL;
        unsigned long parsed = strtoul(thread_option, &end, 10);
        threads = end != thread_option && *end == '\0' && parsed >= 1u && parsed <= 32u ?
            (unsigned)parsed : 0u;
    }
    gpu->engine_2d = gpu_2d_create(gpu->vram, LAMP_GPU_VRAM_SIZE,
        FB_WIDTH, FB_HEIGHT, threads, backend ? backend : "software");
    if (!gpu->engine_2d) {
        free(gpu->firmware_backup); free(gpu->vram); free(gpu);
        return -1;
    }
    function = pci_register_function(vm, 2u, 0u, LAMP_PCI_VENDOR_ID,
                                     LAMP_PCI_GPU_DEVICE_ID,
                                     PCI_CLASS_DISPLAY, PCI_SUBCLASS_VGA, 0u);
    if (!function) {
        gpu_2d_destroy(gpu->engine_2d);
        free(gpu->firmware_backup);
        free(gpu->vram);
        free(gpu);
        return -1;
    }
    gpu->pci_function = function;
    gpu_reset(vm, gpu, 0);
    (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_NOP, 0u,
                               gpu_cmd_nop, gpu);
    (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_2D_FILL_RECT, 0u,
                               gpu_cmd_2d_fill, gpu);
    (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_2D_COPY_RECT, 0u,
                               gpu_cmd_2d_copy, gpu);
    (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_2D_DRAW_LINE, 0u,
                               gpu_cmd_2d_line, gpu);
    (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_RGB565_BLIT,
                               LAMP_GPU_CAP_RGB565_BLIT, gpu_cmd_rgb565_blit, gpu);
    if (gpu_matrix_available(gpu->engine_2d))
        (void)gpu_register_command(gpu, LAMP_GPU_OPCODE_MATRIX_DISPATCH,
                                   LAMP_GPU_CAP_MATRIX_F32, gpu_cmd_matrix, gpu);
    pci_configure_bar(vm, function, 0u, LAMP_GPU_BAR0_SIZE, 0u, 0u,
                      gpu_bar_read32, gpu_bar_write32, NULL, gpu);
    pci_configure_bar(vm, function, 1u, LAMP_GPU_VRAM_SIZE, 0u, 1u,
                      gpu_bar_read32, gpu_bar_write32, NULL, gpu);
    (void)pci_add_pm_capability(function);
    (void)pci_add_msi_capability(function);
    (void)pci_add_express_capability(function, 0u);
    pci_set_irq_pin(function, 1u, INT_GPU);
    vm->gpu = gpu;
    return 0;
}

void gpu_device_shutdown(VM *vm) {
    gpu_state_t *gpu;
    if (!vm) {
        return;
    }
    gpu = (gpu_state_t *)vm->gpu;
    if (!gpu) {
        return;
    }
    gpu_2d_destroy(gpu->engine_2d);
    free(gpu->firmware_backup);
    free(gpu->vram);
    free(gpu);
    vm->gpu = NULL;
}

int gpu_device_register_command(VM *vm, uint32_t opcode,
                                uint32_t capabilities,
                                gpu_command_handler_t handler, void *opaque) {
    if (!vm || !vm->gpu) {
        return -1;
    }
    return gpu_register_command((gpu_state_t *)vm->gpu, opcode, capabilities,
                                handler, opaque);
}

int gpu_device_unregister_command(VM *vm, uint32_t opcode,
                                  gpu_command_handler_t handler, void *opaque) {
    gpu_state_t *gpu;
    gpu_command_slot_t *slot;
    if (!vm || !vm->gpu || opcode >= LAMP_GPU_OPCODE_COUNT || !handler) {
        return -1;
    }
    gpu = (gpu_state_t *)vm->gpu;
    slot = &gpu->command_table[opcode];
    if (slot->handler != handler || slot->opaque != opaque) {
        return -1;
    }
    slot->handler = NULL;
    slot->opaque = NULL;
    slot->capabilities = 0u;
    gpu->extension_caps = 0u;
    for (uint32_t i = 0u; i < LAMP_GPU_OPCODE_COUNT; i++) {
        gpu->extension_caps |= gpu->command_table[i].capabilities;
    }
    return 0;
}
