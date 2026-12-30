# Adreno735

This peridot snapshot of [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno) descends from [UniXNU/Adreno740](https://github.com/UniXNU/Adreno740). The peridot catalog ID is `Adreno735` and the build tree uses `drivers/Adreno735`. The board still invokes `scripts/build-adreno740-kits.py` and `scripts/build-adreno740-accelerator.py`. Both target `build/adreno735/libAdreno735.a`.

The driver owns GMU startup, the CP ring, BOs, native 4 KiB SMMU contexts, fences and cache maintenance. Hardware parameters are selected from the GPU device-tree node (`qcom,chipid` and `reg-names`):

- **Adreno 735 (`0x43030b00`) on `peridot` (SM8635)** uses `Sm8635Platform`. The V57AP board arguments select single-ring operation (`sheng-gpu-preempt=0`). See the [device record](../../porting.toml) for the tested images.
- **Adreno 732 (`0x43030b00`, Mesa FD735 / `gen71100`) on `uke` (Xiaomi Pad 7, SM7675)**: 1.5 MiB GMEM, 2196 KiB preemption record, board GMU counter offset, mode-2 dual-ring preemption, per-process SMMU VM, and IFPC disabled by startup policy.
- **Adreno 740 (`0x43050a01`) on `sheng` (SM8550)**: upstream profile retained.

In dual-ring mode, two priority rings preserve queue FIFO and per-ring page tables. Context switching uses the executed-table snapshot, GMEM save/restore and a preemption postamble. The host scheduling check covers packet sequencing, priority changes and fence-history rollover; board policy selects the mode.

Build and interface details: [documentation](https://unixnu.com/drivers/adreno740). Component sources and dependencies: [catalog](https://unixnu.com/reference/components).

## Fence waits

A waiter sleeps until the completion pass finds its fence written on the ring that issued it; its only timeout is the caller's deadline. The board's GPU interrupt handler requests the pass through `native_adreno_gpu_interrupt(status)`; the pass retires finished jobs, re-evaluates the switch between the two rings and wakes waiters. The hang check runs one pass per period. A wait that pauses under the driver's lock drives the ring switch itself. `gpu-fence-wake=0` keeps the board's timed pause for waiters. Counters: `native_adreno_fence_wake`.

## CPU cache maintenance

The GPU maps its own memory non-cacheable, so it sees what DRAM holds. User BOs are write-combined for the CPU. The GPU context's kernel buffers (SQE, rings, memptrs, preemption records) are declared synchronized (`NativeAdrenoMemory::declareSynchronized`): their users write them through a non-cacheable view or clean what they stored, so map, unmap and submission leave them alone. The first 8 submissions and every 1024th compare the head of each buffer as CPU cache and DRAM hold it; a dirty line ends that trust and restores per-submission cleans. `gpu-maint-all=1` visits every mapping for comparison. Counters: `native_adreno_maint_kind`, `native_adreno_maint_walk`, `native_adreno_sync_audit`, `native_adreno_sync_skips`, `native_adreno_submit_us`. The submission log reads the first IB's words only with `diag=1`.

## CPU page size: 4 KiB or 16 KiB (GPU stays 4 KiB)

The kernel's own granule is read at run time (`NativeAdrenoQueryCpuPages`, `NativeAdrenoCpuPageBytes`, decoder `NativeAdrenoCpuGeometryMatches`): a 4 KiB kernel (TCR TG0=0, TG1=2) and a 16 KiB kernel (TG0=2, TG1=1) are both accepted, a kernel map that disagrees with the compiled page size is not. The GPU side never changes: SMMU tables, logical spans, imports and the VM audit stay 4 KiB-granular.

- **Backing vs logical.** An owned BO's descriptor holds whole CPU pages (`NativeAdrenoMemory::backingAllocationBytes`): a 4 KiB BO on a 16 KiB kernel takes one 16 KiB page and maps its first 4 KiB. `bytes()`/`spans()` are the 4 KiB-granular range the GPU maps; `backingBytes()`/`backingSpans()` are the CPU pages behind it, and every CPU-side operation (zero fill, cache maintenance, cache-mode change, physical descriptors, `ppnum_t` conversion) works on those. Cache-mode changes and `native_pmap_user_mappings` need whole CPU pages, so they are refused for a sub-page span.
- **SMMU table pages.** Each 4096-byte table is the first part of one complete CPU page that nothing else shares (`NativeAdrenoTablePages::backingBytes`), so a 16 KiB kernel spends 16 KiB per table page; overlap detection covers the whole CPU page.
- **Mailbox and status page.** Each is one complete CPU page, not a 4 KiB sub-page, so a client can map them on a 16 KiB kernel.
- **Legacy pool.** `NativeAdrenoPoolMapRange` registers no range on a 16 KiB kernel (its scrub and recycle work in 4 KiB units), so every BO takes the descriptor path; `native_adreno_pool_fallbacks` counts it.

Host regression: `tests/test_hybrid_16k_4k.cpp` (geometry, backing, system BO, import, 16K-backed 4K SMMU tables with 2 MiB/64K/4K mappings), run by `tests/run-core-host.py`.

## Memory accounting and external DRAM pool

`native_adreno_bo_owners` and `native_adreno_bo_sizes` count system BOs by allocating process and size. `native_adreno_import_memory` and `native_adreno_import_owners` count wired imported memory. `native_adreno_view_owners` counts mapped BO views per process.

A board whose kernel manages only a window of DRAM registers free runs outside `[gPhysBase, gPhysBase+gPhysSize)` with `native_adreno_pool_add(physical, bytes)`. Write-combined system BOs take zero-filled pool pages without wiring kernel-window memory; requests outside pool limits fall back to the descriptor path. `gpu-pool=2` returns retired client-viewed pool pages after cache invalidation; `gpu-pool=0` disables the pool. Counters: `native_adreno_pool_state`, `native_adreno_pool_fallbacks`, `native_adreno_pool_zero`.

## Preflight outside the IOKit lock

A native XNU call adapter may invoke `native_adreno_prepare_external` before taking IOUserClient's mapping-exclusion lock to prepare eligible system BO allocations (including pool grants) and nonzero-timeout `WaitFence` calls outside the lock, with `native_adreno_finish_external` handling cleanup after unlock. Readiness is runtime-gated by `native_adreno_preflight_ready` and falls back to the locked path when no adapter is installed. Counters: `native_adreno_preflight_entries`, `native_adreno_wait_preflight`.

## Diagnostics and recovery

- **Hang and switch recovery**: The first 16 hang recoveries record pre-reset CP state, SMMU status and recovery result in the kernel log (and GPU trace metadata with `gpu-trace=1` or `gpu-trace=2`). When a failed ring switch strands unexecuted work, recovery resets the completion fence to the predecessor of the oldest outstanding job and replays it; tasks blamed for an actual execution hang follow the skip policy.
- **Submission rejections**: The first 16 validation failures are retained in `native_adreno_submit_rejections` and GPU trace events (stages in `NativeAdrenoSubmitDiagnostic.h`), excluding busy-ring retries.
- **Frame and counter traces**: `gpu-trace=1` records 65536 submission, retirement, display and render-server thread events; `sheng-gpu-trace=2` with `sheng-diag=2` records opt-in BR performance counters (`NativeGpuPerfCounters.h`, validated against pinned Mesa XML). See [GPU frame diagnostics](https://unixnu.com/porting/gpu-diagnostics).
- **Continuous readers**: `native_gpu_trace_since` copies bounded batches using an independent sequence cursor and nonblocking reads without allocating or taking the GPU lock.
