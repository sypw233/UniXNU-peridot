// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Weak defaults for optional board hooks. A real display, CPU or storage
// provider overrides these definitions when its object is linked.

typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;

struct native_ufs_store_run {
  uint64_t rel;
  uint32_t blocks;
  void *dst;
};

__attribute__((weak, visibility("default"))) void *arm64_platform_sleep_hook;
__attribute__((weak, visibility("default"))) void *arm64_platform_idle_enter_hook;
__attribute__((weak, visibility("default"))) void *arm64_platform_idle_resume_hook;

__attribute__((weak, visibility("default"))) volatile uint32_t native_external_display_active;
__attribute__((weak, visibility("default"))) volatile uint32_t native_legacy_panel_off;
__attribute__((weak, visibility("default"))) volatile uint32_t sheng_system_sleeping;

int native_ufs_store_read(uint64_t, uint32_t, void *);

int native_ufs_store_write(uint64_t, uint32_t, const void *);

__attribute__((weak, visibility("default"))) int
sheng_sched_has_active_gpu_render(void)
{
  return 0;
}

__attribute__((weak, visibility("default"))) int
ml_static_mfree_prepare(unsigned long, unsigned long)
{
  return 0;
}

__attribute__((weak, visibility("default"))) int
native_ufs_store_readv(const struct native_ufs_store_run *runs, uint32_t count)
{
  for (uint32_t index = 0; index < count; index++) {
    const struct native_ufs_store_run *run = &runs[index];
    if (native_ufs_store_read(run->rel, run->blocks, run->dst) != 0) {
      return -1;
    }
  }
  return 0;
}

__attribute__((weak, visibility("default"))) int
native_ufs_store_write_cached(uint64_t block, uint32_t count, const void *source)
{
  // The pinned ShengUfs implements forced writes but not the cached variant.
  // Use that durable path instead of reporting an unsupported write as success.
  return native_ufs_store_write(block, count, source);
}

__attribute__((weak, visibility("default"))) int
native_dsi0_tpg_lock(void)
{
  // No-op lock when Batch 3+4 (PeridotBacklight) is not linked; return 1 so
  // NativeLegacyDisplay DFPS proceeds without tripping its 0xD0FE guard.
  return 1;
}

__attribute__((weak, visibility("default"))) void
native_dsi0_tpg_unlock(void)
{
}
