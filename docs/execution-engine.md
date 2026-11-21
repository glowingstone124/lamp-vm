# Execution engines

Lamp VM keeps the original interpreter as its reference backend and exposes
four runtime-selectable engines. This document describes their source layout,
the decoded direct-threading baseline, and the experimental native JIT.

## Current engines and source layout

- `classic` in `src/engines/classic.c` performs the complete per-instruction
  executable-memory fetch path and then invokes the shared instruction
  semantics.
- `cached` in `src/engines/cached.c` caches translated host addresses while
  validating instruction bytes, MMU epochs, and MMIO epochs.
- `threaded` in `src/engines/threaded.c` builds conservative 16-operation
  decoded blocks and executes them with computed goto on Clang/GCC, with a
  portable switch fallback. Unsupported instructions use `cached`.
- `jit` in `src/engines/jit/jit.c` validates and caches compiled blocks. Both
  ARM64 (`arm64-tier1`) and x86-64 (`x86_64-tier1`) Tier-1 backends emit native
  code for the full hot Polaris integer, immediate bitwise/shift/rotate,
  division, all load/store widths and indexed forms, all 16 conditional
  branches, stack/call/return, and sync operations; unsupported instructions
  resume through `cached` at the same guest PC.
- `src/engines/interpreter_core.c` contains the single authoritative
  implementation of complete ISA semantics used by `classic`, `cached`, and
  threaded fallback.
- `src/engines/engine.c` is the only runtime selector. `src/vm.c` owns VM
  lifecycle, vCPU scheduling, pacing, and device polling, but no engine
  implementation.

JIT target selection lives in `src/engines/jit/codegen.c`. Its platform-neutral
contract is implemented by separate `arm64/` and `x86_64/` codegen and memory
directories, sharing common Fast-TLB/dispatch/stack runtime helpers in
`src/engines/jit/runtime.c`, without mixing native emission into the VM loop.

## Current baseline

The Release build uses `-O3`, frame-pointer omission, and LTO. The shared
interpreter uses a dense opcode switch that Clang lowers to a jump table. LTO
can inline the small engine wrappers and shared helpers across their separate
translation units.

Consequently, replacing the switch with computed goto while retaining one
fetch/decode per instruction is unlikely to be a large improvement by itself.
The more valuable optimization is to cache a short decoded translation block
and execute several decoded operations before returning to the scheduler.

Use `vm benchmark` for repeatable single-core measurements. It separates flat
ALU/control-flow, MMU fetch, RAM load/store, and RAM+MMU workloads. Real guest
boot sampling remains mandatory because an idle loop, MMIO-heavy workload, and
the synthetic loops have very different profiles.

### Interpreting full-system MIPS

`vm benchmark` deliberately sets the virtual clock limit to zero and runs a
small loop made entirely from hot engine operations. A normal BIOS launch is
different in three important ways:

- the default `--cpu-mhz 100` option caps each vCPU at 100 million guest
  instructions per second;
- firmware, the kernel, filesystems, syscalls, interrupts, and device MMIO use
  complex operations such as calls, returns, stack traffic, atomics, and
  indirect control flow that still leave the Tier-0 JIT through `cached`;
- the debugger MIPS field is the recent *retired instruction rate*, not a
  benchmark score. It falls while the guest is idle or blocked for an event.

The guest kernel build defaults to `-O2`, including `user_exec.c`; the private
kernel thread integration test builds and boots that configuration. The block
driver ignores a late completion IRQ while a newer request is still BUSY, and
keeps request ownership until its submitting waiter consumes completion. Device
completion must also be event-driven: the disk worker publishes status under
the disk mutex and raises its interrupt directly, so faster engines cannot
outrun a periodic host poll or observe an interrupt before the matching
completion status.

## Shared decoded-block contract

The threaded and JIT engines consume the same immutable decoded-operation
representation. Their block caches are keyed and guarded by:

- virtual start PC;
- a per-core MMU epoch;
- the translated physical start address;
- an MMIO-layout epoch;
- the raw instruction bytes, revalidated before every block entry.

Blocks stop after 16 instructions, at a page boundary, at stores and supported
control flow, or before an instruction that requires the complete interpreter.
Loads may remain inside a block; their RAM fast path retains a guarded exit for
MMIO, faults, and page-boundary cases. Each decoded operation stores the opcode,
register indices, immediate, and guest PC. Calls, returns, interrupts, faults,
HALT, and uncommon operations currently use shared-interpreter fallback.

This removes repeated instruction translation and decoding without changing
the architectural state representation. The existing interpreter remains the
reference implementation and fallback.

## Direct-threaded engine

The useful form here is a direct-threaded *decoded-block* executor, not a label
table wrapped around the existing one-instruction function.

- Clang/GCC builds may use labels-as-values so each handler has its own indirect
  branch site.
- A portable switch-based decoded-block executor must remain available; the
  project intentionally builds as strict C11 and supports both macOS and Linux.
- The executor batches adjacent decoded blocks into a bounded 256-instruction
  quantum. Stop and interrupt conditions are checked every eight operations
  inside a block and between blocks; pacing remains owned by the VM scheduler.
- Complex operations call the existing CPU-aware memory, interrupt, and device
  helpers first. They can be specialized only after profiling proves it useful.

Keep the computed-goto variant only if an A/B test against the decoded switch
executor shows a repeatable gain. The current raw switch is already a compiler
generated jump table.

## Native JIT (ARM64 and x86-64 Tier-1)

The JIT is opt-in with `--engine jit` and keeps the other three engines intact.
Both `arm64-tier1` (`src/engines/jit/arm64/`) and `x86_64-tier1`
(`src/engines/jit/x86_64/`) share the same runtime context
(`VmJitRuntimeContext` in `src/engines/jit/codegen.h` and `runtime.c`):

- **Expanded hot ISA coverage**: 64-op blocks covering all integer ALU,
  immediate bitwise/shift/rotate (`ANDI`/`ORI`/`XORI`/`SHLI`/`SHRI`/`ROLI`/`RORI`),
  unsigned `DIV`/`MOD` (with cold div-by-zero trap stub), all 8 load and 6
  store widths/indexed forms, all 16 conditional branches (`JZ..RJLE`),
  `CALL`/`RCALL`/`CALLR`/`RET`, `PUSH`/`POP`, `FENCE`, `PAUSE`, and `CPUID`.
- **Shared enter/exit trampoline & direct native block chaining**: each vCPU
  compiles a shared trampoline that saves callee-saved registers once and jumps
  to `chain_entry`. Direct/indirect block exits probe the 2,048-entry direct-
  mapped `ctx->dispatch` table and jump natively across blocks up to the
  1,024-instruction native budget before returning to the VM scheduler.
- **Inline Fast-TLB & out-of-line cold stubs**: loads, stores, calls, returns,
  and stack ops probe a 256-entry per-vCPU `ctx->fast_tlb` (16 bytes per entry:
  `read_vpn`, `write_vpn`, `addend = host_page - guest_vpn_base`) directly in
  native code. Plain-RAM hits execute with zero C calls; MMIO, unaligned,
  fault, and compiled-code-page writes (`write_vpn == UINT32_MAX`) branch to
  out-of-line cold stubs that populate `fast_tlb` and resume.
- **Block-level guest register caching**: hot guest registers (loop-weighted)
  are pinned to host registers across the block (6 callee-saved slots
  `W23..W28` on ARM64; 4 slots `R15, R10, R11, R9` on x86-64, reloading
  caller-saved slots after cold C calls) with dirty-only writeback.
- **Backwards flag-liveness & ALU+branch fusion**: a fixed-point liveness pass
  elides dead `VCPU::flags` materialization, and adjacent ALU+branch pairs fuse
  into native `ADDS`/`SUBS`+`B.cond` or `CBZ`/`CBNZ` (ARM64) and
  `ADD`/`SUB`/`CMP`/`TEST`+`Jcc` (x86-64). `last_ip`/`ip` are materialized
  lazily on cold helper paths and C exits; executed instruction counts are
  batched between control-flow points.
- **Reusable per-vCPU code arena**: 2,048 four-way set-associative slots
  (512 sets x 4 ways, 8 KiB per slot) plus one trampoline slot avoid repeated
  `mmap`/`munmap` churn across the kernel and BusyBox working set.

Code memory obeys strict W^X on every platform:

- macOS arm64 uses `MAP_JIT` and `pthread_jit_write_protect_np(0/1)`;
- macOS x86-64 uses `MAP_JIT` with `PROT_READ | PROT_WRITE` ->
  `mprotect(PROT_READ | PROT_EXEC)`;
- Linux emits into writable pages and changes them to RX with `mprotect`;
- instruction caches are synchronized after emission (`__builtin___clear_cache`);
- pages are never intentionally left writable and executable together on
  non-APRR platforms.

## Invalidation and SMP correctness

When JIT is selected, the VM enables a physical RAM-page generation table, a
lock-free `ram_code_pages` atomic bitmap (1 bit per 4 KiB RAM page), and an
atomic `jit_code_write_epoch`. CPU stores, successful atomic writes,
disk/network/DMA writes, and debugger writes publish a release-ordered
generation increment for every 4 KiB page they touch and bump
`jit_code_write_epoch` whenever any touched page is marked in `ram_code_pages`.
Compiling a block marks its physical code page before snapshotting its
generation and re-checking raw instruction bytes, and compiled code pages never
get `write_vpn` installed in `fast_tlb` so self-modifying writes always trap
through the slow path, invalidate `fast_tlb` + `dispatch`, and side-exit
cleanly.

Current blocks stop at a guest page boundary and require contiguous physical
instruction bytes, so one recorded physical-page generation covers the whole
block. MMU root/control changes and explicit TLB invalidation advance the
per-core `mmu_epoch`, and PCI BAR / MMIO changes advance `mmio_epoch`; any
change to `mmu_epoch`, `mmio_epoch`, or `jit_code_write_epoch` flushes both
`fast_tlb` and `dispatch` on the vCPU before re-entering native code.

## Implementation status and gates

1. Complete: retain `classic` and the Release benchmark as correctness and
   performance baselines.
2. Complete: translated fetch caching, MMU epochs, decoded blocks, and portable
   switch execution.
3. Complete: computed-goto decoded execution behind `--engine threaded`.
4. Complete: ARM64 Tier-1 (`arm64-tier1`) and x86-64 Tier-1 (`x86_64-tier1`)
   native JIT backends with shared Fast-TLB, trampoline + native block
   chaining, block register caching, backwards flag liveness & ALU+branch
   fusion, hot call/ret/push/pop/immediate lowering, strict W^X code memory,
   and `ram_code_pages` / `jit_code_write_epoch` SMP-safe SMC invalidation.
5. Required for every backend change: run all selftests and differential
   instruction/state tests, then boot the full kernel + BusyBox + WM across
   single-core and SMP configurations.

No engine becomes the default until it passes the interpreter's conformance
suite and shows a stable real-guest improvement, not just a dispatch-only
microbenchmark.
