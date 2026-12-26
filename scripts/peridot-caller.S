/* Report the low 32 bits of the first fatal caller, MSB first in 8 rows.
 * CPU1 retains the bounded reset. Only draw into the active peridot console. */
.text

/* Byte offsets from G, the first pixel of the caller grid.  Keep identical in
 * peridot-timer.S: every field is an independent 32-bit word. */
.equ WATCHDOG_EVENT_WORD, -4
.equ WATCHDOG_COMMIT_WORD, -8
.equ WATCHDOG_SHOWN_WORD, -12
.equ WATCHDOG_RESET_REASON, -16
.equ WATCHDOG_HEARTBEAT, -20
.equ WATCHDOG_LAST_GRID, -24
.equ WATCHDOG_RESET_SCRATCH, -32
.equ WATCHDOG_FATAL_WORD, -36

.global _start
_start:
#ifdef PROGRESS_GRID
  // The calling veneer saved the original LR at sp+8. Preserve the arguments
  // and all working registers used by the renderer. Do not mask interrupts.
  stp x0, x1, [sp, #-112]!
  // _unix_syscall passes syscall return value in x3 and errno in x2.
  str w2, [sp, #104]
  stp x2, x3, [sp, #16]
  stp x4, x5, [sp, #32]
  stp x6, x7, [sp, #48]
  stp x8, x9, [sp, #64]
  stp x10, x11, [sp, #80]
  stp x12, x30, [sp, #96]
#ifdef CALLBACK_GRID
  mov w0, w25
#else
  ldr w0, [sp, #120]
#endif
#else
  ldr w0, [sp]                /* unmapped import, saved LR */
  b tag_unmapped
panic_entry:
  ldr w0, [sp]                /* first _panic vararg (assert pointer) */
  b tag_panic
fault_entry:
  b tag_fault
draw:
  msr daifset, #15
#endif
  adrp x1, vinfo
  add x1, x1, :lo12:vinfo
  ldp w2, w3, [x1]
  cmp w2, #2712
  b.ne park
  cmp w3, #1220
  b.ne park
  ldp w2, w3, [x1, #8]
  cmp w2, #32
  b.ne park
  mov w4, #4880
  cmp w3, w4
  b.ne park
  ldr x1, [x1, #16]
  cbz x1, park
  // Fit both rails in the lower 1280 visible rows of the camera crop.
  mov w2, #1344
  mov w3, #4880
  madd x1, x2, x3, x1
#ifndef PROGRESS_GRID
  ldur w15, [x1, #WATCHDOG_COMMIT_WORD]
  mov x5, x1
#ifdef NO_DISPLAY_GRID
  // Preserve fatal diagnostics, including the owned-mutex reset marker.
  b after_pixels
#endif
#endif
#ifdef EVENT_COUNT
  // The final pixel above the grid is scratch space on the peridot console.
  // Reset once per boot. Only CPU0 runs XNU with the timed probe.
  ldr w2, reset_marker
  cmp w2, w0
  b.ne lookup_event
  stur xzr, [x1, #WATCHDOG_RESET_SCRATCH]
  stur wzr, [x1, #WATCHDOG_LAST_GRID]
  stur wzr, [x1, #WATCHDOG_HEARTBEAT]
  stur wzr, [x1, #WATCHDOG_RESET_REASON]
  stur wzr, [x1, #WATCHDOG_SHOWN_WORD]
  stur wzr, [x1, #WATCHDOG_COMMIT_WORD]
  stur wzr, [x1, #WATCHDOG_EVENT_WORD]
  b show_grid
lookup_event:
  ldur w4, [x1, #WATCHDOG_EVENT_WORD]
  lsr w5, w4, #24
  cmp w5, #0xd5
  csel w4, w4, wzr, eq
  ldr w2, syscall_marker
  cmp w0, w2
  b.ne lookup_pc
  // Every completed syscall publishes a full-width heartbeat for CPU1 and
  // advances the two grid heartbeat bits without touching event bits 2..15.
  ldur w5, [x1, #WATCHDOG_HEARTBEAT]
  add w5, w5, #1
  stur w5, [x1, #WATCHDOG_HEARTBEAT]
  add w5, w4, #1
  and w5, w5, #3
  bfi w4, w5, #0, #2
  movz w6, #0xd500, lsl #16
  orr w6, w4, w6
  stur w6, [x1, #WATCHDOG_EVENT_WORD]
  stur w6, [x1, #WATCHDOG_COMMIT_WORD]
  ldp x2, x3, [sp, #16]
  ldrh w2, [x2, #0x4a]
  // w3 is errno. A signed negative errno is reported by the kernel as
  // errno=-1 with the negative syscall return value in the surviving saved
  // return register. Keep the original errno in the high byte and use the
  // low 24 bits for the negative return value; zero means a positive return.
  ldr w16, [sp, #104]
  cmp w16, #0
  b.eq syscall_return_ready
  // Keep the signed return value in the low byte for the current error
  // counter, and preserve the full negative return value in bits 8..31.
  bfi w3, w16, #8, #24
syscall_return_ready:
  // Bits 16..23 count successful preads after the first empty query.
  // Once 536 or 244 returns they hold the latest such errno instead.
  cmp w2, #294
  b.ne check_map
  cmp w3, #12
  b.ne park
  mov w3, #0x2000
  b record_event
check_map:
  cmp w2, #536
  b.eq trace_map
  cmp w2, #244
  b.ne check_read
  orr w4, w4, #0x8000
  b save_errno
trace_map:
  orr w4, w4, #0x4000
save_errno:
  bfi w4, w3, #16, #8
  b save_state
check_read:
  tbz w4, #13, park
  tst w4, #0xc000
  b.ne park
  cbnz w3, park
  cmp w2, #92
  b.eq record_simple_syscall
  // Handle pread_nocancel in addition to pread.
  cmp w2, #153
  b.eq count_read
  cmp w2, #414
  b.ne park
count_read:
  ubfx w5, w4, #16, #8
  cmp w5, #255
  b.eq park
  add w4, w4, #0x10000
  stur w4, [x1, #WATCHDOG_EVENT_WORD]
  // Draw the first two, every eighth and the saturated value.
  cmp w5, #2
  b.lo save_state
  cmp w5, #254
  b.eq save_state
  tst w4, #0x70000
  b.ne park
  b save_state
record_simple_syscall:
  orr w4, w4, #0x2000
  bfi w4, w3, #16, #8
  b save_state
lookup_pc:
  adr x2, event_table
  mov w3, #4
  mov w5, #EVENT_COUNT
event_loop:
  ldr w6, [x2], #4
  cmp w6, w0
  b.eq record_event
  lsl w3, w3, #1
  subs w5, w5, #1
  b.ne event_loop
  // Preserve accumulated events across interleaved cleanup calls, but
  // always display nonzero init exec results.
  lsr w6, w0, #18
  cmp w6, #0x2d0
  b.eq show_grid
  cbnz w4, park
  b show_grid
record_event:
  tst w4, w3
  b.ne park
  orr w4, w4, w3
save_state:
  movz w5, #0xd500, lsl #16
  orr w0, w4, w5
  stur w0, [x1, #WATCHDOG_EVENT_WORD]
  stur w0, [x1, #WATCHDOG_COMMIT_WORD]  // CPU1 samples only committed event words
show_grid:
  // A preempted renderer can otherwise finish over a newer frame.
  stur w0, [x1, #WATCHDOG_SHOWN_WORD]
  mov x5, x1
#ifdef NO_DISPLAY_GRID
  b park
#endif
redraw:
  mov x1, x5
#endif
  mov w2, #0
row:
  mov w3, #0
  mov w6, #0x1010
  movk w6, #0x10, lsl #16
  cmp w2, #64
  b.lo border
  cmp w2, #1216
  b.hs border
  sub w7, w2, #64
  mov w8, #144
  mov w11, w7
  udiv w7, w7, w8
  msub w11, w7, w8, w11
  sub w11, w11, #24
  cmp w11, #96
  b.hs gap
  lsl w7, w7, #2
  b cell
gap:
  mov w6, wzr
  mov w7, #32
  b cell
border:
  mov w6, #0xff00
  mov w7, #32
cell:
  mov w8, #304
  cmp w7, #32
  b.hs pixels
  mov w9, #31
  sub w9, w9, w7
  lsr w9, w0, w9
  tst w9, #1
  mov w10, #0xb0b0
  movk w10, #0xb0, lsl #16
  csel w6, w10, wzr, ne
pixels:
  // Separate bright cells to limit bloom on the low-resolution camera.
  sub w12, w8, #49
  cmp w12, #208
  csel w12, w6, wzr, lo
  cmp w7, #32
  csel w12, w6, w12, hs
  str w12, [x1], #4
  subs w8, w8, #1
  b.ne pixels
  add w7, w7, #1
  add w3, w3, #1
  cmp w3, #4
  b.lo cell
  add x1, x1, #16
  add w2, w2, #1
  cmp w2, #1280
  b.lo row
  dsb sy
after_pixels:
#ifdef EVENT_COUNT
  ldur w4, [x5, #WATCHDOG_SHOWN_WORD]
  cmp w4, w0
  mov w0, w4
  b.ne redraw
#else
  // Only the critical exit stub initializes w13 (prefix), w14 (reason)
  // and w16 (page index). Other fatal grids are single, static pages.
  lsr w2, w0, #28
  cmp w2, #5
  b.ne check_multipage
  // Publish the owned mutex caller after the entire page is visible.
  stur w0, [x5, #WATCHDOG_FATAL_WORD]
  dsb sy
check_multipage:
  cmp w2, #6
  b.lo park
  mrs x2, cntpct_el0
  mrs x3, cntfrq_el0
  add x2, x2, x3, lsl #1
hold_page:
  isb
  mrs x3, cntpct_el0
  cmp x3, x2
  b.lo hold_page
  cmp w0, w14
  b.ne after_reason
  mov w0, w13
  b draw
after_reason:
  cmp w0, w13
  b.ne next_record
  // Skip an absent event page.
  mov w0, w15
  lsr w2, w0, #24
  cmp w2, #0xd5
  b.eq draw
next_record:
  adrp x17, record_data
  add x17, x17, :lo12:record_data
  ldr w3, [x17, #32]
  cbz w3, restart_pages
  cmp w16, #16
  b.hs restart_pages
  // E | 6-bit check | index | little-endian halfword | 00. Include
  // record kind so aborts and PAC reports cannot be combined by mistake.
  ldrh w2, [x17, x16, lsl #1]
  eor w3, w3, w16
  eor w3, w3, w2
  eor w3, w3, w2, lsr #6
  eor w3, w3, w2, lsr #12
  mov w0, #0xe0000000
  bfi w0, w3, #22, #6
  bfi w0, w16, #18, #4
  bfi w0, w2, #2, #16
  add w16, w16, #1
  b draw
restart_pages:
  mov w16, wzr
  mov w0, w14
  b draw
#endif
park:
#ifdef PROGRESS_GRID
  ldp x12, x30, [sp, #96]
  ldp x10, x11, [sp, #80]
  ldp x8, x9, [sp, #64]
  ldp x6, x7, [sp, #48]
  ldp x4, x5, [sp, #32]
  ldp x2, x3, [sp, #16]
  ldp x0, x1, [sp], #112
  ret
#else
  wfe
  b park
  // Bits 31..28 are zero for all supported kernel addresses. Keep the
  // aligned low bits intact so the decoder can still reject glare.
tag_unmapped:
  mov w1, #1
  b tag_pc
tag_panic:
  mov w1, #2
  b tag_pc
tag_fault:
  ldr w0, [sp, #0x138]        /* diagnostic: saved ESR from the Darwin panic state */
  lsr w0, w0, #4              /* keep EC/ISS out of the tag nibble */
  mov w1, #3
tag_pc:
  bfi w0, w1, #28, #4
  b draw
#endif
