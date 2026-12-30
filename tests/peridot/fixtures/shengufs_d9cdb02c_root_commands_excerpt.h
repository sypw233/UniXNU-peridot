// Verbatim excerpt from ShengUfs d9cdb02c RootCommands.h (lines 52-489, 681-733).
// Kept as a fixture so tests/peridot/test_bootlog_policy.py exercises the real upstream slot pool.
struct HardwareTransferPort {
  const UfsSlot &slot;
  uint64_t deadline;
  uint32_t seen = 0;
  uint64_t started = mach_absolute_time ();   // when the wait began: the port polls first and sleeps only past its spin budget
  uint32_t doorbell () { seen = hostCompletionCount (slot.index); return (read32 (gHost.hc, 0x58) & slot.bit) ? 1U : 0U; }
  uint32_t interrupt () { return read32 (gHost.hc, 0x20); }
  uint32_t completedOcs () {
    if (gUfsCoherent) ufsCoherentAcquire ();
    else if (!gListUncached) cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  bool expired () { return mach_absolute_time () >= deadline; }
  void delay () { hostWaitCompletion (slot.index, seen, started); }
};

static void putBe32 (uint8_t *at, uint32_t value)
{
  at[0] = static_cast<uint8_t> (value >> 24);
  at[1] = static_cast<uint8_t> (value >> 16);
  at[2] = static_cast<uint8_t> (value >> 8);
  at[3] = static_cast<uint8_t> (value);
}

static uint32_t loadBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// Issue the UPIU already placed in the slot's command descriptor through its request list entry. `direction` is
// the UTRD data direction (0 none, 1 from host, 2 to host). Direction 1 is reachable only through hostWrite4k, which
// confines it to the persistent store window. Returns the overall command status
// (0 = completed) in *ocs. Timeout/fatal status quarantines the allocation. Commands of different slots run concurrently:
// each touches only its own entry, descriptor and data area, and rings only its own doorbell bit (writing 0 bits has no effect).
// hostSubmit's halves: hostIssue rings the doorbell (*deadline: when the command times out); hostAwait polls for its completion.
// One caller may have commands of several slots outstanding between them.
// Zero copy (Linux ufshcd and Apple's storage drivers DMA straight into the request's pages): a physical region description table
// built from the caller's buffer (hostBuildPrds) instead of the slot's data area. Up to kMaxPrds entries of up to 256 KiB each, at most
// kXferMax per command; the caller's buffer gets the cache maintenance the data area otherwise gets.
struct UfsPrd { uint64_t addr; uint32_t bytes; };
static constexpr unsigned kMaxPrds = (kUcdStride - kPrdtOffset) / 16;
static constexpr uint32_t kXferMax = 1U << 20, kPrdMax = 256U << 10;
static bool gZeroCopy = true;
// Data commands by path, for the log: straight to or from the caller's pages, or through the slot's data area with a copy.
static volatile uint64_t gDirectCommands = 0, gStagedCommands = 0;
// Commands in flight, for the log: when each slot's doorbell rang (0 while the slot has no command out) and the command's opcode (the
// SCSI opcode, or the UPIU transaction type for others). The log names the oldest, so a command that does not complete is visible.
static volatile uint64_t gSlotIssuedAt[kSlots] = {};
static volatile uint8_t gSlotOpcode[kSlots] = {};

static unsigned hostBuildPrdsToTable (const void *buffer, uint64_t bytes, uint32_t *table);

static IOReturn hostIssue (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline,
                           uint32_t *ocs, const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                           bool quarantine = true)
{
  *ocs = 15;
  if (prds > kMaxPrds || (prds && !buffer)) return kIOReturnBadArgument;
  if (!timeoutUs || dataBytes > (prds ? kXferMax : kDataMax) || (dataBytes & 3) ||
      (dataBytes ? (direction != 1 && direction != 2) : direction != 0)) return kIOReturnBadArgument;
  if (gHost.poisoned) return kIOReturnNotReady;
  if (read32 (gHost.hc, 0x58) & slot.bit) {
    if (quarantine) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    return recordTransport (kIOReturnBusy, *ocs);
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    if (quarantine) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    return recordTransport (kIOReturnIOError, *ocs);
  }
  gRootDiagnostic.command++;
  gRootDiagnostic.type = slot.ucd[0];
  gRootDiagnostic.lun = slot.ucd[2];
  gRootDiagnostic.opcode = slot.ucd[gRootDiagnostic.type == 1 ? 16 : 12];
  gRootDiagnostic.scsi = 0xffff;
  gRootDiagnostic.response = 0;
  gRootDiagnostic.protocol = 0;
  gRootDiagnostic.residual = 0;
  gRootDiagnostic.sense = 0;
  uint8_t *utrd = slot.utrd;
  uint64_t ucdPhys = slot.ucdPhys;
  uint32_t *words = reinterpret_cast<uint32_t *> (utrd);
  for (unsigned index = 0; index < 8; index++) {
    words[index] = 0;
  }
  // I (bit 24): the completion sets IS.UTRCS and raises the interrupt (UFSHCI UTRD dword 0; Linux ufshcd UTP_REQ_DESC_INT_CMD).
  words[0] = 0x10000000U | (direction << 25) | (hostInterruptMode () ? 1U << 24 : 0U);
  words[2] = 0x0fU;
  words[4] = static_cast<uint32_t> (ucdPhys);
  words[5] = static_cast<uint32_t> (ucdPhys >> 32);
  words[6] = (512U >> 2) | ((kRspOffset >> 2) << 16);
  const unsigned entries = dataBytes ? (prds ? prds : 1U) : 0U;
  words[7] = entries | ((kPrdtOffset >> 2) << 16);
  if (dataBytes) {
    uint32_t *table = reinterpret_cast<uint32_t *> (slot.ucd + kPrdtOffset);
    if (prds && !prd) {
      if (hostBuildPrdsToTable (buffer, dataBytes, table) != prds) return kIOReturnBadArgument;
    } else {
      uint64_t sum = 0;
      for (unsigned i = 0; i < entries; ++i) {
        const uint64_t address = prds ? prd[i].addr : slot.dataPhys;
        const uint32_t bytes = prds ? prd[i].bytes : dataBytes;
        if (!bytes || bytes > kPrdMax || (bytes & 3) || (address & 3)) return kIOReturnBadArgument;
        table[4 * i] = static_cast<uint32_t> (address);
        table[4 * i + 1] = static_cast<uint32_t> (address >> 32);
        table[4 * i + 2] = 0;
        table[4 * i + 3] = bytes - 1;
        sum += bytes;
      }
      if (sum != dataBytes) return kIOReturnBadArgument;
    }
  }
  if (!gListUncached && !gUfsCoherent) cacheCivac (slot.utrd, 32);
  cacheCivac (slot.ucd, kPrdtOffset + 16 * (entries ? entries : 1U));
  if (gUfsCoherent || gUfsProbing) {
    ufsCoherentRelease ();
  } else if (dataBytes) {
    const void *target = prds ? buffer : slot.data;
    if (direction == 1) cacheClean (target, dataBytes);
    else cacheCivac (target, dataBytes);
  }
  if (!hostInterruptMode ()) hostWrite (0x20, 1);  // Acknowledge completion only; preserve error evidence. With interrupts the handler does.
  clock_interval_to_deadline (timeoutUs, kMicrosecondScale, deadline);
  __atomic_or_fetch (&gOutstanding, slot.bit, __ATOMIC_RELEASE);
  gSlotOpcode[slot.index] = slot.ucd[slot.ucd[0] == 1 ? 16 : 12];
  __atomic_store_n (&gSlotIssuedAt[slot.index], mach_absolute_time (), __ATOMIC_RELAXED);
  hostWrite (0x58, slot.bit);
  return kIOReturnSuccess;
}

// `direction` is the command's UTRD data direction. Only data the device wrote (2) is invalidated after the command: the device does
// not change the data of a write (1), which was cleaned to memory before the doorbell, so its cache lines need nothing (Linux's
// arch_sync_dma_for_cpu returns at once for DMA_TO_DEVICE). An invalidate there would also drop a line a CPU wrote to the caller's
// page while the command ran.
static IOReturn hostAwait (const UfsSlot &slot, uint32_t dataBytes, uint64_t deadline, uint32_t *ocs, const void *buffer = nullptr,
                           unsigned direction = 2, bool quarantine = true)
{
  HardwareTransferPort port = { slot, deadline, 0 };
  UfsTransferPoll state;
  UfsTransferEnd end = pollUfsTransfer (port, state);
  __atomic_store_n (&gSlotIssuedAt[slot.index], 0, __ATOMIC_RELAXED);
  if (end == UfsTransferEnd::Completed) {
    __atomic_and_fetch (&gOutstanding, ~slot.bit, __ATOMIC_RELEASE);
    hostWaitDone (port.started);
  }
  gRootDiagnostic.polls = state.polls;
  gRootDiagnostic.dbSeen = state.doorbellSeen;
  gRootDiagnostic.isSeen = state.interruptSeen;
  *ocs = state.ocs;
  if (end != UfsTransferEnd::Completed) {
    // No cancel/reset/retry: the controller may still own the buffer, even
    // with DB=0. Keep it allocated and prohibit all subsequent CPU writes.
    if (quarantine) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    return recordTransport (end == UfsTransferEnd::Timeout ? kIOReturnTimeout : kIOReturnIOError, *ocs);
  }
  if (gUfsCoherent) {
    ufsCoherentAcquire ();
  } else {
    cacheInvalidate (slot.ucd, kPrdtOffset);
    if (gUfsProbing) {
      ufsCoherentAcquire ();
    } else if (dataBytes && direction != 1) {
      cacheInvalidate (buffer ? buffer : slot.data, dataBytes);
    }
  }
  gRootDiagnostic.response = loadBe32 (slot.ucd + kRspOffset);
  return recordTransport (*ocs == 0 ? kIOReturnSuccess : kIOReturnIOError, *ocs);
}

static IOReturn hostSubmit (const UfsSlot &slot, uint32_t direction, uint32_t dataBytes, uint32_t timeoutUs, uint32_t *ocs)
{
  uint64_t deadline = 0;
  IOReturn result = hostIssue (slot, direction, dataBytes, timeoutUs, &deadline, ocs);
  return result != kIOReturnSuccess ? result : hostAwait (slot, dataBytes, deadline, ocs, nullptr, direction);
}

static bool hostClearUcd (const UfsSlot &slot, bool quarantine = true)
{
  if (gHost.poisoned) return false;
  // Check before touching the command/response area, not just before ringing.
  if (read32 (gHost.hc, 0x58) & slot.bit) {
    if (quarantine) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    recordTransport (kIOReturnBusy, 15);
    return false;
  }
  if (read32 (gHost.hc, 0x20) & kUfsFatalStatus) {
    if (quarantine) {
      gHost.poisoned = true;
      gHost.ready = false;
    }
    recordTransport (kIOReturnIOError, 15);
    return false;
  }
  uint32_t *words = reinterpret_cast<uint32_t *> (slot.ucd);
  for (unsigned index = 0; index < (kPrdtOffset + 16) / 4; index++) {
    words[index] = 0;
  }
  return true;
}

static IOReturn hostProtocolError (uint32_t reason)
{
  gRootDiagnostic.protocol = reason;
  gHost.ready = false;
  gHost.poisoned = true;
  return recordTransport (kIOReturnIOError, gRootDiagnostic.ocs);
}

// Validate a completed response before interpreting zero-filled status bytes.
// Protocol codes: 1 type, 2 task tag, 3 LUN, 4 length/EHS, 5 query echo,
// 6 short/overrun transfer, 7 nonzero NOP result.
static IOReturn hostResponseHeader (const UfsSlot &slot, uint8_t type, uint8_t lun, uint8_t tag)
{
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[0] != type) return hostProtocolError (1);
  if (rsp[3] != tag) return hostProtocolError (2);
  if (rsp[2] != lun) return hostProtocolError (3);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (rsp[8] || length > 512 - 32) return hostProtocolError (4);
  return kIOReturnSuccess;
}

// Bring-up commands (NOP, query, the wake-up SCSI commands) run on slot 0 before any other command can start.
static IOReturn hostNop (void)
{
  const UfsSlot slot = ufsSlot (0);
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  slot.ucd[3] = 1;
  uint32_t ocs = 15;
  IOReturn result = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (result != kIOReturnSuccess) return result;
  result = hostResponseHeader (slot, 0x20, 0, 1);
  if (result != kIOReturnSuccess) return result;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[6] || rsp[7]) return hostProtocolError (7);
  return kIOReturnSuccess;
}

// Run a SCSI command. direction 0: no data, 1: host -> device from the DMA data area (already filled by the caller), 2: device
// -> host into the DMA data area. Callers other than hostWrite4k never pass direction 1.
// The task tag is the slot's request list entry, unique among the commands in flight. hostScsiIssue builds and rings the command,
// hostScsiAwait waits for it and checks its response; hostScsiDir runs both.
static IOReturn hostScsiIssue (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                               uint32_t dataBytes, uint32_t timeoutUs, uint64_t *deadline, uint32_t *scsiStatus,
                               const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr,
                               bool quarantine = true)
{
  *scsiStatus = 0xffff;
  if (!cdb || !cdbLength || cdbLength > 16 || dataBytes > (prds ? kXferMax : kDataMax) || direction > 2 ||
      (dataBytes & 3) || (dataBytes ? !direction : direction)) return kIOReturnBadArgument;
  if (!hostClearUcd (slot, quarantine)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  ucd[0] = 0x01;                      // COMMAND UPIU
  ucd[1] = direction == 2 ? 0x40 : direction == 1 ? 0x20 : 0x00;   // R: data in, W: data out
  ucd[2] = lun;
  ucd[3] = tag;
  putBe32 (ucd + 12, dataBytes);
  for (unsigned index = 0; index < cdbLength; index++) {
    ucd[16 + index] = cdb[index];
  }
  uint32_t ocs = 0xf;
  return hostIssue (slot, direction ? direction : 0U, dataBytes, timeoutUs, deadline, &ocs, prd, prds, buffer, quarantine);
}

static IOReturn hostScsiAwait (const UfsSlot &slot, uint8_t lun, uint32_t dataBytes, uint64_t deadline, uint32_t *scsiStatus,
                               const void *buffer = nullptr, unsigned direction = 2)
{
  *scsiStatus = 0xffff;
  uint32_t ocs = 0xf;
  IOReturn status = hostAwait (slot, dataBytes, deadline, &ocs, buffer, direction);
  if (status != kIOReturnSuccess) return status;
  const uint8_t tag = static_cast<uint8_t> (slot.entry);
  status = hostResponseHeader (slot, 0x21, lun, tag);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = slot.ucd + kRspOffset;
  *scsiStatus = (uint32_t (rsp[6]) << 8) | rsp[7];
  gRootDiagnostic.scsi = *scsiStatus;
  gRootDiagnostic.residual = loadBe32 (rsp + 12);
  unsigned length = (unsigned (rsp[10]) << 8) | rsp[11];
  if (length) {
    unsigned senseLength = (unsigned (rsp[32]) << 8) | rsp[33];
    if (length < 2 || senseLength > length - 2) return hostProtocolError (4);
    const uint8_t *sense = rsp + 34;
    if (senseLength >= 14 && ((sense[0] & 0x7f) == 0x70 || (sense[0] & 0x7f) == 0x71))
      gRootDiagnostic.sense = (uint32_t (sense[2] & 15) << 16) | (uint32_t (sense[12]) << 8) | sense[13];
    else if (senseLength >= 4 && ((sense[0] & 0x7f) == 0x72 || (sense[0] & 0x7f) == 0x73))
      gRootDiagnostic.sense = (uint32_t (sense[1] & 15) << 16) | (uint32_t (sense[2]) << 8) | sense[3];
  }
  if (!*scsiStatus && ((rsp[1] & 0x60) || gRootDiagnostic.residual)) return hostProtocolError (6);
  IOReturn result = *scsiStatus == 0 ? kIOReturnSuccess : kIOReturnNotReady;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}

static IOReturn hostScsiDir (const UfsSlot &slot, uint8_t lun, const uint8_t *cdb, unsigned cdbLength, unsigned direction,
                             uint32_t dataBytes, uint32_t timeoutUs, uint32_t *scsiStatus,
                             const UfsPrd *prd = nullptr, unsigned prds = 0, const void *buffer = nullptr)
{
  uint64_t deadline = 0;
  IOReturn status = hostScsiIssue (slot, lun, cdb, cdbLength, direction, dataBytes, timeoutUs, &deadline, scsiStatus, prd, prds, buffer);
  return status != kIOReturnSuccess ? status
                                    : hostScsiAwait (slot, lun, dataBytes, deadline, scsiStatus, prds ? buffer : nullptr, direction);
}

// The original read-only entry point: data, when present, always flows device -> host.
static IOReturn hostScsi (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t dataBytes,
                          uint32_t timeoutUs, uint32_t *scsiStatus)
{
  if (dataBytes && !toHost) { *scsiStatus = 0xffff; return kIOReturnBadArgument; }
  return hostScsiDir (ufsSlot (0), lun, cdb, cdbLength, dataBytes ? 2U : 0U, dataBytes, timeoutUs, scsiStatus);
}

// Query read request (opcode 0x03 READ ATTRIBUTE / 0x05 READ FLAG). Returns the value field.
static IOReturn hostQueryRead (uint8_t opcode, uint8_t idn, uint32_t *value)
{
  if (!value || (opcode != 3 && opcode != 5)) return kIOReturnBadArgument;
  const UfsSlot slot = ufsSlot (0);
  if (!hostClearUcd (slot)) return kIOReturnNotReady;
  uint8_t *ucd = slot.ucd;
  ucd[0] = 0x16;                      // QUERY REQUEST
  ucd[3] = 1;
  ucd[5] = 0x01;                      // standard read request (header dword 1, byte 1)
  ucd[12] = opcode;
  ucd[13] = idn;
  uint32_t ocs = 0xf;
  IOReturn status = hostSubmit (slot, 0, 0, 200000, &ocs);
  if (status != kIOReturnSuccess) {
    return status;
  }
  status = hostResponseHeader (slot, 0x36, 0, 1);
  if (status != kIOReturnSuccess) return status;
  const uint8_t *rsp = ucd + kRspOffset;
  if (rsp[10] || rsp[11]) return hostProtocolError (4);
  if (rsp[12] != opcode || rsp[13] != idn || rsp[14] || rsp[15]) return hostProtocolError (5);
  if (rsp[6] != 0) {
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnError);
    return kIOReturnError;
  }
  *value = loadBe32 (rsp + 20);
  return kIOReturnSuccess;
}

// ---- Command slots ------------------------------------------------------------------------------------------------
// gSlotCount slots exist (hostSlotsInit: what the DMA region and the request list hold). With more than one, the last is kept for
// the panic path, which must not wait, and the others form the pool that block I/O takes a slot from for one command.
static unsigned gSlotCount = 1;
static uint32_t gSlotFree = 1;
static IOLock *gSlotLock = nullptr;
// Pool statistics (under gSlotLock): slots taken now, the most taken at once, takes that had to wait for a slot.
static volatile uint32_t gSlotsBusy = 0;
static uint32_t gSlotsPeak = 0;
static uint64_t gSlotWaits = 0;
static volatile uint32_t gSlotWaitersNow = 0;   // takers waiting for a slot now, for the log
// With the pool empty, takers queue in arrival order and a freed slot goes straight to the oldest of them (no thread can be passed over).
struct UfsSlotWaiter { UfsSlotWaiter *next; int slot; };
static UfsSlotWaiter *gSlotWaitHead = nullptr, *gSlotWaitTail = nullptr;
// Hybrid completion waits (as Linux's hybrid block polling): a wait polls for its first gSpinUs microseconds, then sleeps on the
// completion interrupt. Short commands complete while polling; long ones leave the CPU after the budget.
static uint32_t gSpinUs = 200;
// Set once by the panic path (native_ufs_log_panic). The CPUs that still run may hold a slot forever, so with one slot it is tried for
// 200 ms and then used anyway. Commands only poll (TransferPoll.h), so they also run with interrupts masked.
static bool gHostPanic = false;

static void hostSlotsInit (unsigned count, IOLock *lock)
{
  gSlotCount = count < 1 ? 1 : count > kSlots ? kSlots : count;
  gSlotFree = gSlotCount > 1 ? (1U << (gSlotCount - 1)) - 1 : 1;
  gSlotLock = lock;
}

// Returns the slot to use; *pooled says whether it must be given back.
static UfsSlot hostSlotTake (bool *pooled)
{
  *pooled = false;
  if (gHostPanic) {
    if (gSlotCount > 1) return ufsSlot (gSlotCount - 1);
    for (unsigned tries = 0; tries < 200000; tries++) {
      if (IOLockTryLock (gSlotLock)) {
        const bool free = gSlotFree & 1;
        if (free) gSlotFree = 0;
        IOLockUnlock (gSlotLock);
        if (free) { *pooled = true; break; }
      }
      IODelay (1);
    }
    return ufsSlot (0);
  }
  IOLockLock (gSlotLock);
  unsigned index;
  if (gSlotFree) {
    index = static_cast<unsigned> (__builtin_ctz (gSlotFree));
    gSlotFree &= ~(1U << index);
  } else {
    ++gSlotWaits;
    UfsSlotWaiter waiter = { nullptr, -1 };
    if (gSlotWaitTail) gSlotWaitTail->next = &waiter; else gSlotWaitHead = &waiter;
    gSlotWaitTail = &waiter;
    __atomic_fetch_add (&gSlotWaitersNow, 1, __ATOMIC_RELAXED);
    while (waiter.slot < 0) IOLockSleep (gSlotLock, &waiter, THREAD_UNINT);
    __atomic_fetch_sub (&gSlotWaitersNow, 1, __ATOMIC_RELAXED);
    index = static_cast<unsigned> (waiter.slot);
  }
  const uint32_t busyNow = __atomic_add_fetch (&gSlotsBusy, 1, __ATOMIC_RELAXED);
  if (busyNow > gSlotsPeak) gSlotsPeak = busyNow;
  IOLockUnlock (gSlotLock);
  *pooled = true;
  return ufsSlot (index);
}

static void hostSlotGive (const UfsSlot &slot, bool pooled)
{
  if (!pooled) return;
  if (gHostPanic) { gSlotFree |= 1U << slot.index; return; }   // no sleeper wakes in a panic
  IOLockLock (gSlotLock);
  __atomic_sub_fetch (&gSlotsBusy, 1, __ATOMIC_RELAXED);
  if (UfsSlotWaiter *waiter = gSlotWaitHead) {
    gSlotWaitHead = waiter->next;
    if (!gSlotWaitHead) gSlotWaitTail = nullptr;
    waiter->slot = static_cast<int> (slot.index);
    IOLockWakeup (gSlotLock, waiter, true);
  } else {
    gSlotFree |= 1U << slot.index;
  }
  IOLockUnlock (gSlotLock);
}

// Verbatim hostWrite4k/hostSyncCache excerpt (lines 681-733).
// WRITE(10) of `blocks` 4096-byte blocks from src to lba on LUN 0; iterative (no kernel-stack PRD array or recursion).
static IOReturn hostWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua = false)
{
  if (!gHost.ready || !src || !blocks || blocks > kXferMax / 4096 || lun != 0 || !hostInWindow (lba, blocks)) {
    return kIOReturnBadArgument;
  }
  uint32_t done = 0;
  while (done < blocks) {
    const uint32_t rem = blocks - done;
    uint32_t chunk = rem;
    const uint8_t *curSrc = static_cast<const uint8_t *> (src) + uint64_t (done) * 4096;
    unsigned prds = hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, nullptr);
    if (!prds && chunk > kDataMax / 4096) {
      chunk = kDataMax / 4096;
      prds = hostBuildPrdsToTable (curSrc, uint64_t (chunk) * 4096, nullptr);
    }
    const uint64_t curLba = lba + done;
    bool pooled;
    const UfsSlot slot = hostSlotTake (&pooled);
    gRootDiagnostic.lba = curLba;
    __atomic_fetch_add (prds ? &gDirectCommands : &gStagedCommands, 1, __ATOMIC_RELAXED);
    if (!prds) memcpy (slot.data, curSrc, chunk * 4096U);
    uint8_t cdb[10] = { 0x2a, uint8_t (fua ? 0x08 : 0), uint8_t (curLba >> 24), uint8_t (curLba >> 16), uint8_t (curLba >> 8), uint8_t (curLba),
                        0, uint8_t (chunk >> 8), uint8_t (chunk), 0 };
    uint32_t scsi = 0;
    IOReturn status;
    for (unsigned attempt = 0;; ++attempt) {
      status = hostScsiDir (slot, 0, cdb, 10, 1, chunk * 4096U, 15000000, &scsi, nullptr, prds, prds ? curSrc : nullptr);
      if (!hostRetryable (status, scsi, attempt)) break;
    }
    hostSlotGive (slot, pooled);
    if (status != kIOReturnSuccess) return status;
    done += chunk;
  }
  return kIOReturnSuccess;
}

// SYNCHRONIZE CACHE(10) for the whole LUN: every write that completed before this call is on the medium when it returns.
static IOReturn hostSyncCache (void)
{
  if (!gHost.ready || (!gStoreOpen && !gLogOpen)) return kIOReturnNotReady;
  bool pooled;
  const UfsSlot slot = hostSlotTake (&pooled);
  uint8_t cdb[10] = { 0x35 };
  uint32_t scsi = 0;
  IOReturn status;
  for (unsigned attempt = 0;; ++attempt) {
    status = hostScsiDir (slot, 0, cdb, 10, 0, 0, 10000000, &scsi);
    if (!hostRetryable (status, scsi, attempt)) break;
  }
  hostSlotGive (slot, pooled);
  return status;
}
