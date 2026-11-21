# 基础 2D 绘图与线程支持

## 仓库结构与原有能力

这是完整的 32 位 LampVM 系统，而不是单独的图形库。

| 层 | 入口 | 职责 |
|---|---|---|
| 宿主 VM | `src/vm.c`、`src/engines/` | 每 vCPU 一个 pthread，四种执行引擎，SMP/中断/虚拟时钟 |
| 虚拟 PCI GPU | `src/io_devices/gpu/gpu.c` | BAR/MMIO、VRAM、命令表、damage、page flip、cursor |
| Guest 内核 | `kernel/src/sched*.c`、`kernel/src/irq.c` | 多核任务调度、上下文切换、syscall、资源回收 |
| Guest 图形 | `kernel/src/gpu.c`、`kernel/src/compositor.c` | 绘图命令提交、窗口合成、双缓冲 |
| Guest 用户态 | `user/lib/`、`user/include/lamp/` | syscall 封装、libc、基础线程库 |
| 显示前端 | `tools/lampvm-debugger/`、`src/vnc.c` | 消费宿主 framebuffer 的图像快照 |

原有 `FILL_RECT`、`COPY_RECT`、`DRAW_LINE`、`RGB565_BLIT` 已经将 Guest
逐像素操作卸载到宿主 C，但仍在调用 vCPU 上串行计算；`--engine threaded`
指解释器的 dispatch 方式，与用户线程无关。原有 `sched_spawn()` 是内核任务
入口，不能直接用作用户线程。

## 宿主 2D 后端

`gpu_2d.c` 提供同步绘图执行器，供现有 GPU 命令调用；Guest ABI 不变。

- `software`：非 Apple 宿主的默认后端。面积达到 32,768 像素时将 fill、RGB565 转换以及无
  垂直依赖的 copy 分到常驻 pthread 工作线程，调用线程也参与计算。小任务
  直接执行，垂直重叠拷贝保持有序的 memmove 语义。
- `metal`：macOS 使用原生 Metal 队列执行 fill、copy、RGB565 和 FP32 矩阵运算。旧的 `vulkan` 选择值在 macOS 上也选择 Metal。
- `vulkan`：非 Apple 宿主上的 `gpu_2d_vk.c` 使用 Vulkan 1.1 compute 与 SPIR-V，实现 fill、
  copy、RGB565 最近邻缩放转换。源数据先拍快照，GPU 写入独立输出 buffer，
  通过 compute→host memory barrier、fence、必要的 flush/invalidate 完成后，
  才把结果复制到规范 VRAM。重叠 copy 的结果与矩形快照一致。
- `auto`：macOS 的默认模式。对至少 65,536 像素的绘图任务尝试平台 GPU，初始化或执行
  失败回退到软件。强制 `vulkan` 时失败会返回错误，不会冒充 GPU 成功。
- Bresenham line 保留 CPU 路径；其单条线最多 640 个像素。

同一执行器的提交由 mutex 串行化，工作线程只写不重叠的行；所有任务在命令
返回前完成。直接访问 VRAM 的调用方仍须与提交互斥。VM 原有 MMIO 锁负责这一
点，前端仍读取原有带行锁的 scanout。back buffer、page flip 和 cursor 路径
继续由设备层管理。

macOS 构建默认启用 `VM_GPU_METAL`。其他平台找到 Vulkan SDK 时可以启用 2D Vulkan 后端。全静态 Linux 构建默认使用软件实现。

```sh
cmake -S . -B build -DVM_GPU_METAL=ON
cmake --build build -j
LAMP_GPU_BACKEND=metal LAMP_GPU_THREADS=4 ./build/lampvm run bios/boot.bin --cores 4

# 可移植的软件并行路径；threads 包括调用线程，范围为 1..32，默认 4。
LAMP_GPU_BACKEND=software LAMP_GPU_THREADS=4 ./build/lampvm run bios/boot.bin --cores 4
```

CLI 与 debugger native core 使用同一 CMake 配置。macOS 直接链接 Metal 和 Foundation，运行时编译内嵌的 MSL。Guest 矩阵接口见 [Guest matrix compute](graphics.md#guest-matrix-compute)。

非 Apple 宿主的 Vulkan 2D shader 源码和已编译的 C 数组都在仓库内。修改后可运行以下命令。

```sh
glslangValidator -V --target-env vulkan1.1 --vn lamp_gpu_2d_spv \
  -o src/io_devices/gpu/gpu_2d_spv.h src/io_devices/gpu/gpu_2d.comp
```

这仍是同步 v1 设备：没有异步 guest command queue、跨帧 batching 或零拷贝
scanout。提交、快照与读回有固定开销，不能假定每种 640×480 工作负载都比 CPU
快。可使用 `LAMP_GPU_BACKEND=software` 显式选择软件实现。

## Guest 基础线程 API

`user/include/lamp/thread.h` 与 `user/lib/libthread.c` 提供：

- `lamp_thread_create(entry, arg, stack, size)`：返回 TID 或负 errno。
- `lamp_thread_join(tid, &value)`：进程主线程等待并回收一个线程，取回完整的
  32 位返回值；重复 join 返回 `-ESRCH`，self join 返回 `-EINVAL`。
- `lamp_thread_self()`、`lamp_thread_exit(value)`、`lamp_thread_yield()`。
- `lamp_mutex_lock/trylock/unlock`：使用 Lamp CAS 和 release store，竞争时
  yield，不屏蔽用户线程的抢占。

```c
#include <lamp/thread.h>
static unsigned char stack[16384] __attribute__((aligned(16)));
static uint32_t work(void *arg) { return (uint32_t)(uintptr_t)arg + 1; }

/* 在进程主线程中： */
lamp_thread_t t = lamp_thread_create(work, (void *)41, stack, sizeof(stack));
uint32_t result;
if (t > 0 && lamp_thread_join(t, &result) == 0) { /* result == 42 */ }
```

栈须位于已加载用户镜像或 heap 的可写区域，16 字节对齐且至少 4096 字节；
它在 join 返回前属于新线程。内核验证执行权限、写权限、溢出和栈重叠后才写
启动参数，不会在拒绝重复栈时覆盖另一个线程的启动现场。

用户线程共享代码、数据、heap 和进程文件描述符表，拥有不同 TID、相同 PID；
cwd、umask、signal 配置从创建者继承。它们可在多个 vCPU 上运行。
`errno` 和 `libsys_errno` 使用稳定的任务槽索引隔离，heap 元数据由 mutex 保护。

线程拥有独立的用户 C 栈、架构 call/data/ISR 栈。线程组运行期间，各任务还
使用独立的内核 syscall call/data/C 栈。后者复用现有栈池的第二个槽，使阻塞 syscall 的局部变量和
中断返回现场能随任务迁移，不会被同 CPU 的另一个线程覆盖。调度器另存每 CPU
的轮转游标，避免低槽号任务反复 yield 导致新线程饥饿。zombie 只有实际切回
调度器后才能被 join/waitpid 回收，避免释放仍在使用的栈。
创建第一个线程时才为主线程启用此路径；最后一个线程被 join 后恢复原有的
单用户任务 IRQ 入口，已分配的额外栈保留供下一次线程创建重用，进程退出时释放。
块设备完成 IRQ 也会检查硬件是否仍为 BUSY，并由提交者消费完成状态后再释放
请求所有权，防止迟到的上一次 IRQ 错误完成下一次读请求。

主线程退出会等待并回收剩余用户线程，再关闭进程 fd。仍有线程（包括尚未
join 的 zombie）时 `execve/vfork` 返回 `EBUSY`，防止当前固定地址空间被覆盖。
栈池同时服务内核任务和用户线程；创建失败返回 `EAGAIN`，不保证能创建 64 个
用户线程。

这是一套基础 Lamp API，并非完整 POSIX pthread：仅主线程拥有 join 权，尚无
detach、cancel、条件变量、通用 TLS 或完整的进程级 signal 语义；stdio、环境
变量、rand 等其他共享 libc 状态仍需应用自行加锁。主线程等待退出的语义也意味
着应用必须先通知长期运行的工作线程结束。

## 验证方式

```sh
ctest --test-dir build --output-on-failure
./build/lampvm test
```

`gpu_2d_test` 对软件单线程、四线程和平台 GPU 后端分别执行 240 个随机及全屏操作、
越界拒绝、双 surface 隔离和 80 次并发提交，并比较整个 VRAM（包括保护字节）。
硬件后端测试要求计数证明 320 次命令实际进入 compute 路径；驱动不可用时明确
标记 skip。CPU Vulkan 驱动不计作硬件加速设备。

真实 Guest 测试会编译私有 kernel 和用户程序、复制磁盘，在副本中替换 `/bin/sh`，
保留原始镜像和已有构建产物。所有 Guest 编译单元使用 `-O2`。

```sh
LAMP_GPU_BACKEND=software python3 kernel/tests/thread_vm_test.py \
  --clang /path/to/lamp-clang --ld /path/to/ld.lld \
  --core-lib /path/to/liblampvm_core.dylib --cores 4 --engine 1 \
  --output /tmp/lampvm-thread-test
```

覆盖共享 PID/不同 TID、共享 fd、私有 errno、并发 malloc/free、480 次受锁保护
的计数更新、用户栈 canary、32 位返回值、非法入口/栈/重复 join、80 次栈重用、
exec/vfork 拒绝，以及主线程退出等待最后一个工作线程。`--engine` 的 0..3
对应 classic、cached、threaded、jit；多核测试还要求观察到多个 CPU 实际执行。
失败会保存串口、CPU 和内存诊断，便于复现。

### 历史实测（2026-11-11，MoltenVK 后端）

宿主为 macOS / Apple M3 Max，Vulkan 使用 MoltenVK ICD。Linux/Windows 的
Vulkan 驱动尚未实测。

| 检查 | 结果 |
|---|---|
| Release CLI 与 debugger native core | 构建通过，无编译 warning |
| CTest（含 Vulkan，启用 Khronos validation layer） | 5/5 通过；没有 VUID/validation error 输出 |
| Vulkan 独立绘图 | 320 次实际 GPU 提交，完整 VRAM 与软件参考逐字节一致 |
| CPU 绘图线程池 TSan | 通过；包含 80 次多调用线程提交 |
| ASan + UBSan | CPU CTest 4 项通过，未构建的 Vulkan 项明确 skip；VM 自测 105 条 PASS / 0 FAIL |
| 普通 Release VM 自测 | 105 条 PASS / 0 FAIL |
| 用户线程，四核 classic/cached/threaded/JIT | 四种引擎均通过，观察到多个 CPU 执行 |
| 用户线程，单核 cached | 通过，含轮转公平性与栈重用 |
| Vulkan + 四核 cached + `-O2` 内核 | 通过，保存并检查实际 framebuffer |
| IRQ 挂起/迁移回归，四核 cached | 200 次 yield/sleep/read 通过 |
| 用户态库 | 13 个编译单元全部编译通过 |

Guest 自测与图形捕获使用私有磁盘副本；未覆盖或安装到原始 `disk.img`。

### 已知的原有进程回归

现有磁盘中的 BusyBox 能启动并执行内建命令，但执行外部 `/bin/echo` 后，
恢复父进程的路径可在用户地址 `0x02025dd0` 附近触发对 `0xfffffffc` 的读取
fault。使用工作前已有的 `build-kernel/kernel.elf` 做对照，同样复现该 fault。
这条 vfork/exec 父进程恢复路径仍未修复；它不是线程 API 的通过项，也不能用
线程自测通过推断完整进程兼容性。线程组仍存活时会按上述约定拒绝 exec/vfork。
