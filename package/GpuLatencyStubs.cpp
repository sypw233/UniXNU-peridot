// SPDX-License-Identifier: BSD-2-Clause-Patent
// The shared GPU bring-up path records optional boot-latency probes. Peridot
// currently keeps those probes disabled, so this file supplies the no-op ABI
// until the full latency store is linked into the persistent diagnostics.
#include <stddef.h>
#include <stdint.h>

extern "C" {

void
boot_latency_record(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
    uint64_t, uint64_t)
{
}

void
boot_latency_start(void)
{
}

int
boot_latency_enabled(void)
{
	return 0;
}

void
boot_latency_fault_drain(void)
{
}

void
boot_latency_waiter(int, uint64_t, unsigned, uint64_t, unsigned, int,
    unsigned, unsigned, const uint64_t[12], const uint64_t[12])
{
}

uint32_t
boot_latency_snapshot(void *, uint32_t)
{
	return 0;
}

uint32_t
boot_latency_flight_read(unsigned, uint64_t *, void *, uint32_t, uint64_t *)
{
	return 0;
}

void
boot_latency_flight_identity(int, uint64_t, const char *)
{
}

}
