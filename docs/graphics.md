# Graphics Device

## Implemented display path

LampVM keeps the firmware framebuffer for BIOS and early-kernel output, then
adds a PCI dumb-display endpoint at `00:02.0` (`1DB7:2000`, class `03:00:00`).
The current kernel enumerates the endpoint, validates its ABI, copies the
existing firmware scanout into PCI VRAM, and publishes that image with a page
flip. Only after that succeeds does the framebuffer console switch its writes
to VRAM. If the endpoint is absent or validation/submission fails, the console
continues using the firmware framebuffer.

The fixed mode is `640x480`, stride `2560`, XRGB8888. The device exposes:

| BAR | Size | Type | Purpose |
|---|---:|---|---|
| BAR0 | 4 KiB | 32-bit memory | Control/status registers |
| BAR1 | 4 MiB | 32-bit prefetchable memory | Guest-visible VRAM |

The ABI constants and register offsets live in
`include/lampvm/device_abi.h`, shared by the host and guest kernel.

## Control ABI v1

BAR0 reports magic `LPG1`, ABI version 1, capabilities, status, geometry,
format, and VRAM size. The mutable state consists of:

- current and pending scanout offsets;
- a damage rectangle (`x`, `y`, `width`, `height`);
- command submission/completion sequence numbers;
- interrupt status, enable, and write-one-to-ack registers;
- cursor X/Y and control registers for the fixed 12x18 cursor plane;
- a 2D destination-surface offset, destination rectangle/color, and source/end
  coordinates;
- an indexed opcode, eight argument registers, synchronous submit doorbell,
  and result register.

Commands are `ENABLE`, `DISABLE`, `FLUSH`, `PAGE_FLIP`, `CURSOR_UPDATE`, and
`RESET`, plus the synchronous 2D commands `FILL_RECT`, `COPY_RECT`, and
`DRAW_LINE`.
`FLUSH` publishes the requested damage rectangle from the current VRAM
scanout. `PAGE_FLIP` validates the pending offset, makes it current, and
publishes the whole frame. Page flips complete synchronously in v1 and may
raise MSI; this is a completion interrupt, not a modeled vertical blank.

`CURSOR_UPDATE` applies position, visibility, and button-state changes without
publishing or recomposing a scanout buffer. The host restores the old cursor
footprint from current VRAM and overlays the cursor at its new position under
framebuffer row locks. Consequently SDL and VNC observe the same cursor plane,
while the guest compositor continues to own only the underlying scene.

## Indexed command table

Devices advertising `COMMAND_TABLE` expose a 256-entry, directly indexed
handler table. The guest writes `CMD_OPCODE`, `CMD_ARG0..7`, and finally a
nonzero value to `CMD_SUBMIT`; `CMD_RESULT` immediately reports `OK`,
`BAD_OPCODE`, `BAD_ARGS`, or `BACKEND_ERROR`. Lookup is O(1) and does not grow
into a switch/if chain as commands are added.

The opcode space is partitioned so later APIs do not collide:

| Range | Owner |
|---:|---|
| `0x00` | `NOP` |
| `0x01..0x3f` | core and portable 2D commands |
| `0x40..0x7f` | future portable 3D commands |
| `0x80..0xff` | concrete platform/backend commands |

The current 2D opcodes are `2D_FILL_RECT`, `2D_COPY_RECT`,
`2D_DRAW_LINE`, and `RGB565_BLIT`. Their arguments include the destination-surface offset, so a
submission is self-contained and does not depend on a separately selected
surface. The older `COMMAND` bitmask remains available for ABI compatibility;
its bits also use a handler lookup table and its 2D entries forward into the
same opcode implementations.

Host backends extend the table through `gpu_device_register_command()` in
`src/io_devices/gpu/gpu.h`. A registration supplies an opcode, capability bits,
a handler, and private state. Duplicate registration is rejected, capability
bits remain advertised while at least one owning handler is registered, and
unregistration recomputes them. The handler receives a stable context with the
VM, VRAM mapping, geometry/format, and an immutable argument snapshot. This is
the intended boundary for later Metal, Vulkan, Direct3D, or software 3D
implementations; the base device advertises neither `3D` nor `PLATFORM_3D`
until such a handler is installed. Commands needing more than eight scalar
arguments should place a versioned descriptor or command buffer in BAR1 and
pass its VRAM offset and byte length; each backend must bounds-check those
values before consuming them.

## 2D engine

The portable commands can execute through a CPU worker pool, native Metal on macOS,
or the optional Vulkan 2D backend on other hosts. Configuration, synchronization, and tests are described
in [2D and threading](basic-2d-threading.md). The synchronous guest ABI is unchanged.

The optional `2D_FILL`, `2D_COPY`, and `2D_LINE` capability bits expose a
minimal fixed-mode accelerator. `2D_DST_OFFSET` selects any aligned BAR1 region
large enough for one complete 640x480 surface. This lets the compositor render
into either back buffer without changing the active scanout.

- `FILL_RECT` writes one solid XRGB8888 rectangle.
- `COPY_RECT` copies a rectangle within the selected surface. Horizontal and
  vertical overlap have memmove semantics, so it is suitable for scrolling.
- `DRAW_LINE` rasterizes an inclusive one-pixel Bresenham line.

Commands complete synchronously. Invalid surfaces, empty/out-of-range
rectangles, or commands containing multiple 2D operation bits set
`BAD_COMMAND` and raise the existing error interrupt when enabled. Rendering to
an offscreen surface changes only VRAM; rendering to the active scanout also
updates the host shadow and preserves the cursor overlay.

The kernel API in `kernel/include/kernel/gpu.h` adds generic opcode submission,
target selection, clear, solid fill, outline rectangle, line, and overlapping
rectangle-copy helpers.
The 2D helpers prefer the indexed table and fall back to the legacy bitmask for
older devices.
Outline rectangles are composed from at most four fills. The framebuffer
console routes its fill primitive through this API and retains its software
fallback when the capability is absent.

A `640x480x4` frame consumes 1,228,800 bytes. The 4 MiB BAR holds two complete
scanout buffers at offsets `0` and `0x12C000`, with roughly 1.65 MiB left for
future surfaces. The v1 capability advertises `SHADOW_SCANOUT`: BAR1 is guest
VRAM, while the host's existing framebuffer is the presentation surface.
Flush/page-flip atomically copy damage or a frame into that surface. Any
4-byte-aligned scanout offset for which a complete frame fits inside BAR1 is
valid.

## Kernel takeover and fallback

`kernel/src/gpu.c` performs PCI driver validation and calls the framebuffer
console attach path. The console then:

- writes glyphs directly into BAR1;
- submits one 8x16 damage rectangle for ordinary glyph updates;
- uses 2D fill/copy for clear and scroll when available, with the original
  software VRAM path as fallback;
- enables MSI for page-flip completion and device errors, but not for every
  character flush.

On the host, the display device snapshots the firmware framebuffer before its
first enable. `DISABLE` or `RESET` restores that snapshot. The kernel also
detaches the PCI console after a device-error MSI, so the original scanout is
a runtime fallback as well as a probe-time fallback.

## Window manager and screen ownership

The framebuffer is a text console only during firmware and early kernel boot.
After PCI display, audio, and Ethernet probing, `kernel/src/graphics.c` hands
the framebuffer to the kernel window manager in `kernel/src/wm.c`. WM v0 provides:

- a fixed-size window table with visibility, position, z-order, title, accent,
  and client text lines;
- desktop, panel, window-frame, title-bar, focus, and shadow composition;
- `create`, `move`, `raise`, `show/hide`, and content-line kernel APIs;
- click-to-raise behavior for overlapping windows;
- two scanout buffers with full-scene composition into the back buffer followed
  by a PCI page flip;
- a PS/2 pointer backed by the PCI GPU cursor plane, with a software fallback.

Mouse IRQ has priority `0xD0`, above the timer (`0xC0`) and ordinary device
completion (`0xA0`). Its common movement path coalesces consecutive PS/2
packets and writes only the cursor registers; it never recomposes or page-flips
the desktop or takes the compositor's drawing lock. This models the latency
split used by real display stacks: input and cursor-plane updates remain
independent of the lower-frequency window compositor. If the cursor capability
is absent, a save-under fallback updates only the union of the old and new
cursor rectangles. Window mutations currently do a full back-buffer composition.

Runtime terminal traffic is deliberately separate from that screen:

- kernel logs and stdout/stderr are always written to the serial device;
- TTY input and local echo use the serial device through the host terminal or
  Kotlin debugger terminal;
- PS/2 keyboard input from the Kotlin VGA window is injected through the
  debugger input ABI and remains separate from the serial shell;
- PS/2 three-byte mouse packets drive the WM pointer, while button 1 selects and
  raises the topmost hit-tested window;
- the panic path re-enables framebuffer text, clears the graphical screen, and
  displays the panic diagnostics there as well as on serial.

## Kotlin debugger presentation

The host presentation reads coherent `640x480` ARGB framebuffer snapshots
through the versioned debugger ABI and scales them with nearest-neighbor
filtering in a separate Compose window. Both firmware framebuffer writes and
PCI GPU publication still converge on the same scanout memory, so the frontend
does not need device-specific rendering code. Pointer capture recenters the
host pointer and forwards relative motion as complete PS/2 packets. The legacy
PS/2 compatibility FIFO remains independent of the active 8042 queue.

## Current limitations

- one fixed mode and pixel format;
- no true vblank timing, EDID, mode setting, alpha blending, scaling, rotation,
  or concrete 3D backend (the opcode ranges and registration boundary exist);
- the cursor plane has a fixed shape and hotspot rather than programmable cursor
  image memory;
- synchronous shadow publication rather than zero-copy host scanout;
- no userspace DRM/KMS-style ownership or mapping API;
- the compositor and window objects are kernel-owned; there is no userspace
  surface/event ABI yet;
- window mutations recompose a complete frame; pointer movement bypasses the
  compositor through the cursor plane;
- no pointer dragging, resizing, keyboard focus, or application event delivery;
- early-boot and panic console scroll still requires a software VRAM copy.

The PCI audio endpoint and reusable DMA completion-ring ABI are documented in
`docs/audio.md`.

### Windowed RGB565 video

The portable indexed command `LAMP_GPU_OPCODE_RGB565_BLIT` (0x04) is advertised
by `LAMP_GPU_CAP_RGB565_BLIT`. Its eight arguments are target VRAM offset,
destination x/y/width/height, source IOVA, source width/height. The source is
packed RGB565LE, read synchronously through IOMMU device 3 (GPU). Bounds and DMA
permissions are validated before drawing. Nearest-neighbor conversion/scaling
updates a back buffer, or atomically publishes a live target with the cursor.
The kernel WM uses this for its aspect-fitted video client, with a software
fallback for devices without the capability.

## Guest matrix compute

On macOS the CLI and debugger use Metal directly. The guest static library
`liblampvk.a` implements a fixed compute subset of Vulkan. It records commands
in Lamp user memory and submits matrix jobs through syscall 63. The PCI device
translates the buffers and encodes native MSL kernels on an `MTLCommandQueue`.
The host build requires the Apple frameworks. Vulkan-Headers are a compile-time
dependency of the **guest** library.

From the repository root, build the host and the guest archive and test ELF with
the Lamp target clang and a Khronos Vulkan-Headers include directory.

```sh
cmake -S . -B build -DVM_GPU_METAL=ON -DVM_GPU_VULKAN=OFF
cmake --build build
LAMP_CLANG=/path/to/lamp/bin/clang VULKAN_HEADERS=/path/to/include user/build_vk_matrix.sh
```

The default guest outputs are `build-user/vk-matrix/liblampvk.a` and
`gpu-matrix-test` in the same directory. Link the archive with the guest libc
and libsys, and use a kernel built with `SYS_GPU_MATRIX`. Run the test ELF in
that guest and look for `[gpu-matrix] PASS`. The host selects Metal in its
default auto mode when available. Set `LAMP_GPU_BACKEND=metal` to require it
or `software` to exercise the unavailable-device case.

`lamp_vk_matrix_open` supplies one queue, one reusable primary command buffer,
one pipeline layout and three built-in pipelines. The application owns and
externally synchronizes each context. With an open context named `gpu`, this example records an in-place
transpose of two rows and three columns. The caller checks each returned
`VkResult` and keeps the arrays and binding record alive through submission.

```c
#include <lamp/vk_matrix.h>

float a[6] = {1, 2, 3, 4, 5, 6};
LampVkMatrixBindings bindings = {a, NULL, a, sizeof(a), 0, sizeof(a)};
VkDescriptorSet set = lamp_vk_matrix_set(&bindings);
uint32_t shape[] = {2, 3, 0};
VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
vkBeginCommandBuffer(gpu.commands, &begin);
vkCmdBindPipeline(gpu.commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.transpose);
vkCmdBindDescriptorSets(gpu.commands, VK_PIPELINE_BIND_POINT_COMPUTE, gpu.layout, 0, 1, &set, 0, NULL);
vkCmdPushConstants(gpu.commands, gpu.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(shape), shape);
vkCmdDispatch(gpu.commands, 1, 1, 1);
vkEndCommandBuffer(gpu.commands);
VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .commandBufferCount = 1, .pCommandBuffers = &gpu.commands};
vkQueueSubmit(gpu.queue, 1, &submit, VK_NULL_HANDLE);
```

For FP32 row-major operands, `matmul` takes A[m,k] and B[k,n], `add` takes
two [m,n] inputs and `transpose` takes A[m,n] and writes C[n,m]. Set k to zero
for add and transpose. Dimensions range from 1 to `gpu.maxDimension` (256).
The local size is (64,1,1). Dispatch `(m*n + 63)/64` groups in X for a full
matrix. A smaller X updates only the corresponding input-index prefix, including
its scattered destinations for transpose. The profile supports 32 dispatches
per recording, synchronous submissions, and overlapping input/output buffers.
User-created SPIR-V pipelines, graphics, semaphores and fences are outside
this initial compute profile.

The device advertises `LAMP_GPU_CAP_MATRIX_F32` when the native pipeline and
staging buffers exist. Indexed command `0x05` takes the words
`[pipeline, m, n, k, A_iova, B_iova, C_iova, invocation_limit]` in order.
A zero invocation limit covers the full matrix. The kernel checks user read/write access. The device checks bus
master enable, dimensions, RAM bounds, and GPU IOMMU permissions before
dispatching. Input snapshots precede execution and output is published only
after successful Metal command-buffer completion.
