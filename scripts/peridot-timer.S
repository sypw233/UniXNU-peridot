/* RAM-only peridot early-boot probes. Both entries run with the MMU off.
 * No stack, kernel services, interrupts or writable kernel text required.
 * PSCI CPU_ON context is the address of the first pixel of the blue band.
 */
.equ WATCHDOG_IDLE_SECONDS, 420
.equ WATCHDOG_ABSOLUTE_SECONDS, 900
.equ WATCHDOG_RESET_GRACE_SECONDS, 8

/* Scratch words immediately above the caller grid at G.  Keep these byte
 * offsets identical in peridot-caller.S and BootLog readers. */
.equ WATCHDOG_EVENT_WORD, -4
.equ WATCHDOG_COMMIT_WORD, -8
.equ WATCHDOG_SHOWN_WORD, -12
.equ WATCHDOG_RESET_REASON, -16
.equ WATCHDOG_HEARTBEAT, -20
.equ WATCHDOG_LAST_GRID, -24
.equ WATCHDOG_FATAL_WORD, -36

.text
.global _start
_start:
  mov x19, x0
  ldr x20, [x19, #0x28]
  ldr x4, [x19, #0x38]
  ldr x5, [x19, #0x48]
#ifdef TRACK_PROGRESS
  mov x6, #4880
  cmp x4, x6
  b.ne reset
  cmp x5, #2712
  b.ne reset
  cbz x20, reset
  /* CPU1 receives G itself as its PSCI context, so every field has one
   * unambiguous base.  The acknowledgement overwrites G's first pixel and
   * is replaced when the caller renders the first grid frame. */
  ldr x6, =1344*4880
  add x20, x20, x6
  stur wzr, [x20, #WATCHDOG_EVENT_WORD]
  stur wzr, [x20, #WATCHDOG_COMMIT_WORD]
  stur wzr, [x20, #WATCHDOG_SHOWN_WORD]
  stur wzr, [x20, #WATCHDOG_RESET_REASON]
  stur wzr, [x20, #WATCHDOG_HEARTBEAT]
  stur wzr, [x20, #WATCHDOG_LAST_GRID]
  stur wzr, [x20, #WATCHDOG_FATAL_WORD]
#else
  mul x4, x4, x5
  lsr x4, x4, #4
  bic x4, x4, #7
  add x20, x20, x4
#endif
  str wzr, [x20]
  dsb sy
  movz w0, #3
  movk w0, #0xc400, lsl #16  /* PSCI CPU_ON 64 */
  mov x1, #0x100
  adr x2, timer_cpu
  mov x3, x20
  smc #0
  cbnz w0, reset
  mrs x4, cntpct_el0
  mrs x5, cntfrq_el0
  add x4, x4, x5
wait_ack:
  ldr w6, [x20]
  cmn w6, #1
  b.eq acknowledged
  isb
  mrs x6, cntpct_el0
  cmp x6, x4
  b.lo wait_ack
  b reset
acknowledged:
  mov x0, x19
  b target
.balign 16
timer_cpu:
  msr daifset, #15
  mrs x4, cntpct_el0
  mrs x5, cntfrq_el0
  cbz x5, reset
  mov x6, #WATCHDOG_IDLE_SECONDS
#ifdef TRACK_PROGRESS
  /* PSCI passes G in x0. */
  mov x7, x0
  mov x8, #WATCHDOG_ABSOLUTE_SECONDS
  madd x8, x5, x8, x4   // absolute limit, independent of renderer activity
  mov x9, x4
  mov w10, wzr
  mov w13, wzr
  mov w16, wzr
#endif
  madd x4, x5, x6, x4
  mov w6, #-1
  str w6, [x0]
  dsb sy
wait_timeout:
  isb
  mrs x6, cntpct_el0
#ifdef TRACK_PROGRESS
  cmp x6, x8
  b.hs reset_absolute
  cmp x6, x4
  b.hs reset_idle
  cmp x6, x9
  b.lo wait_timeout
  add x9, x6, x5
  ldur w11, [x7, #WATCHDOG_FATAL_WORD]
  lsr w12, w11, #28
  cmp w12, #5
  b.eq reset_owned_mutex
  ldur w11, [x7, #WATCHDOG_COMMIT_WORD]
  ldur w15, [x7, #WATCHDOG_SHOWN_WORD]
  ldur w14, [x7, #WATCHDOG_HEARTBEAT]
  cmp w11, w10
  b.ne check_grid
  cmp w15, w16
  b.ne check_shown
  b check_heartbeat
check_grid:
  cbz w11, wait_timeout
  b refresh_idle
check_shown:
  cbz w15, wait_timeout
  b refresh_idle
check_heartbeat:
  /* The full counter avoids a four-state alias at one-second sampling.
   * It advances only on syscall completion (or later, real UFS reads),
   * never from a bare timer interrupt. */
  cmp w14, w13
  b.eq wait_timeout
refresh_idle:
  mov w10, w11
  mov w16, w15
  mov w13, w14
  mov x12, #WATCHDOG_IDLE_SECONDS
  madd x4, x5, x12, x6
  b wait_timeout
#else
  cmp x6, x4
  b.lo wait_timeout
#endif
#ifdef TRACK_PROGRESS
reset_idle:
  // Leave a bounded window for BootLog to publish the reason and final sync.
  movz w11, #1
  movk w11, #0xa11d, lsl #16
  b reset_marked
reset_absolute:
  movz w11, #2
  movk w11, #0xa11d, lsl #16
  b reset_marked
reset_owned_mutex:
  mov w10, w11
  movz w11, #3
  movk w11, #0xa11d, lsl #16
  b store_last_grid
reset_marked:
  cbnz w10, store_last_grid
  mov w10, w16
store_last_grid:
  stur w10, [x7, #WATCHDOG_LAST_GRID]
  stur w11, [x7, #WATCHDOG_RESET_REASON]
  dsb sy
  mrs x6, cntpct_el0
  mov x12, #WATCHDOG_RESET_GRACE_SECONDS
  madd x12, x5, x12, x6
reset_grace:
  isb
  mrs x13, cntpct_el0
  cmp x13, x12
  b.lo reset_grace
#endif
reset:
  movz w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
  b reset
