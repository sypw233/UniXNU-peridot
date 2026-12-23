// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Weak adapters for the optional persistent GPU-pool path. Peridot's current
// XNU does not yet carry uke's private-pool reservation and physical-descriptor
// close notification patches. A weak zero range keeps the driver on its normal
// VM allocation fallback. The notification reports unsupported, so a pool view
// remains untracked instead of claiming that its pages are reusable.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

extern "C" {

__attribute__((weak)) uint64_t ml_gpu_pool_base;
__attribute__((weak)) uint64_t ml_gpu_pool_size;
__attribute__((weak)) uint32_t ml_outside_memory_pages;

__attribute__((weak)) kern_return_t
iokit_physical_descriptor_close_notify(IOMemoryDescriptor *, void (*)(void *),
    void *)
{
	return kIOReturnUnsupported;
}

}
