// SPDX-License-Identifier: BSD-2-Clause-Patent
// A fault while reading a user stack must not block the persistent log writer.
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/misc_protos.h>
#include <pexpert/pexpert.h>

extern int nprocs;
extern void boot_process_capture(void);
static unsigned started;
enum { RapidSamples = 300, RapidPeriodMs = 100 };
volatile unsigned boot_process_rapid_passes, boot_process_rapid_active;

static void capture_worker(void *argument, wait_result_t result) {
  (void)argument;
  (void)result;
  thread_set_thread_name(current_thread(), "boot_process_probe");
  for (;;) {
    if (nprocs > 0) {
      // Short-lived early boot services can exist for less than the regular
      // two-second period. Once the first child exists, sample at 10 Hz for
      // 30 seconds so focused roles such as launchd_cache_loader and
      // prng_seedctl are captured before they exit.
      if (!boot_process_rapid_active && nprocs > 1)
        boot_process_rapid_active = 1;
      boot_process_capture();
      if (boot_process_rapid_active &&
          boot_process_rapid_passes < RapidSamples)
        ++boot_process_rapid_passes;
    }
    const unsigned rapid = boot_process_rapid_active &&
      boot_process_rapid_passes < RapidSamples;
    assert_wait_timeout((event_t)&started, THREAD_UNINT,
                        rapid ? RapidPeriodMs : 2000, NSEC_PER_MSEC);
    thread_block(THREAD_CONTINUE_NULL);
  }
}

void boot_process_start(void) {
  unsigned enabled = 0;
  if (!PE_parse_boot_argn("boot-ui-trace", &enabled, sizeof enabled) || enabled != 1) return;
  if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) return;
  thread_t thread;
  if (kernel_thread_start_priority(capture_worker, NULL, MINPRI_KERNEL, &thread) == KERN_SUCCESS) {
    thread_deallocate(thread);
    printf("sheng-log: process stack capture enabled\n");
  } else {
    __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    printf("sheng-log: process stack worker could not start\n");
  }
}
