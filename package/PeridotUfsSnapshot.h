// SPDX-License-Identifier: MIT
#ifndef PERIDOT_UFS_SNAPSHOT_H
#define PERIDOT_UFS_SNAPSHOT_H

#include <stdint.h>

// NativeUfs log/export entry points return one of these values.  BUSY is only
// legal before a command has been submitted: it means a bounded host-lock wait
// expired, so the caller may retry without touching DMA or stopping the writer.
enum peridot_ufs_io_status {
  PERIDOT_UFS_IO_ERROR = 0,
  PERIDOT_UFS_IO_OK = 1,
  PERIDOT_UFS_IO_BUSY = 2,
};

enum peridot_ufs_failure_category {
  PERIDOT_UFS_FAILURE_NONE = 0,
  PERIDOT_UFS_FAILURE_QUARANTINED = 1,
  PERIDOT_UFS_FAILURE_RESPONSE = 2,
};

// The most recent real transport failure, copied out of the live diagnostic
// state when recordTransport observes it.  Snapshots and later successful
// commands never clear or overwrite this latch; only another real failure
// updates it.  A lock-wait timeout is tracked separately and does not enter
// this latch because no command was submitted.
struct peridot_ufs_failure {
  uint32_t valid, category, ready, poisoned;
  const char *stage;
  uint64_t lba, list, far;
  uint32_t command, type, opcode, lun;
  uint32_t ocs, scsi, result, protocol, residual, sense;
  uint32_t polls, doorbell, interrupt, db_seen, interrupt_seen;
  uint32_t hcs, hce, run_stop, ahit;
};

// Passive snapshot of NativeUfs's cached software state.  It performs no MMIO,
// allocation, command submission or blocking lock wait.  lock_state is
// 0=absent, 1=free and 2=held; lock_busy is the corresponding 0/1 result of
// this snapshot's non-blocking probe.  lock_wait_timeouts counts bounded lock
// waits that expired before command submission, while command_failures counts
// quarantined transport failures after a command or its preflight state was
// accepted by hostSubmit/hostClearUcd.  The fields are sampled independently
// and are diagnostic evidence, not an atomic view of the controller.
struct peridot_ufs_snapshot {
  uint32_t present, ready, poisoned, lock_state, host_panic;
  const char *stage;
  uint64_t lba;
  uint32_t command, type, opcode, lun;
  uint32_t ocs, scsi, result, protocol, residual, sense;
  uint32_t polls, doorbell, interrupt, db_seen, interrupt_seen;
  uint32_t diag_reads, diag_failures;
  uint64_t reads, failures;
  uint32_t log_io_failures, log_sync_attempts, log_sync_failures;   // log_io_failures is an alias of command_failures
  uint32_t lock_busy, lock_wait_timeouts, command_failures;
  struct peridot_ufs_failure last_failure;
};

// CPU0 and CPU1 share six 32-bit words immediately above the peridot
// framebuffer checkpoint grid at G.  The entry probe derives G from
// the running video console's vinfo; BootLog samples the same words through that
// existing ABI.  flags bit 0 means the vinfo ABI and G were valid, while bit 1
// means the event/commit pair remained unchanged across the bounded read.
enum {
  PERIDOT_WATCHDOG_PRESENT = 1u << 0,
  PERIDOT_WATCHDOG_STABLE = 1u << 1,
};
struct peridot_watchdog_snapshot {
  uint32_t flags;
  uint32_t event_word;   // G-4: CPU0 live event word
  uint32_t commit_word;  // G-8: last event word committed for CPU1/display
  uint32_t shown_word;   // G-12: word most recently shown on the grid
  uint32_t reset_reason; // G-16: 0xa11d0001 idle, 0xa11d0002 absolute, 0xa11d0003 owned mutex
  uint32_t heartbeat;    // G-20: full completed-syscall counter
  uint32_t last_grid;    // G-24: grid word latched by CPU1 before reset
};

#endif
