// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Weak defaults for optional board hooks. A real display, CPU or storage
// provider overrides these definitions when its object is linked.

typedef int int32_t;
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

// Weak defaults for optional Batch 3+4 cross-batch hooks (CPU hotplug, GPU HFI
// idle vote, USB charger/APSD notifications, BT/OPP/proximity telemetry).
// Real providers in later batches override these strong/weak definitions.
__attribute__((weak, visibility("default"))) volatile uint32_t native_bt_stats[16];
__attribute__((weak, visibility("default"))) volatile uint32_t native_gpu_opp_info[4];
__attribute__((weak, visibility("default"))) volatile uint32_t native_hid_prx_mode;

__attribute__((weak, visibility("default"))) _Bool
native_adreno_exec_if_idle(_Bool (*cb)(void *), void *arg)
{
  (void)cb;
  (void)arg;
  return 0;
}

__attribute__((weak, visibility("default"))) int
peridot_cpu_set_online(int cpu_id, int online)
{
  (void)cpu_id;
  (void)online;
  return -1;
}

__attribute__((weak, visibility("default"))) int
peridot_gpu_hfi_vote_idle(uint32_t opp_idx, uint32_t bw_idx, uint32_t *out_mhz)
{
  (void)opp_idx;
  (void)bw_idx;
  if (out_mhz) {
    *out_mhz = 0;
  }
  return -1;
}

__attribute__((weak, visibility("default"))) void
peridot_usb_notify_charger(int32_t usb_online, int32_t adap_type, int32_t real_type)
{
  (void)usb_online;
  (void)adap_type;
  (void)real_type;
}

__attribute__((weak, visibility("default"))) uint32_t
peridot_usb_take_apsd_rerun_hint(void)
{
  return 0;
}

// Weak defaults for optional Batch 6 cross-batch hooks (Wi-Fi HUD/staging
// telemetry and read-only touch palm state for QSH ear/palm detection).
__attribute__((weak, visibility("default"))) volatile uint32_t native_touch_palm;
__attribute__((weak, visibility("default"))) volatile int native_wifi_xpc_stage = -1;
__attribute__((weak, visibility("default"))) volatile int native_wifi_xpc_status = -1;
__attribute__((weak, visibility("default"))) volatile int native_wifi_bin_stage = -1;
__attribute__((weak, visibility("default"))) volatile int native_wifi_bin_status = -1;

__attribute__((weak, visibility("default"))) void
native_hid_hud_set_line(unsigned idx, const char *text, uint32_t bgra_color)
{
  (void)idx;
  (void)text;
  (void)bgra_color;
}

// Weak defaults for optional PeridotUsbSerial cross-batch telemetry hooks
// (Bluetooth, MPSS/baseband, PSCI, scheduler diagnostics, live profiler, oslog).
__attribute__((weak, visibility("default"))) volatile uint32_t armcpu_psci_off_cnt;
__attribute__((weak, visibility("default"))) volatile uint32_t armcpu_psci_resume_cnt;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_bl_vmm_stats[2];
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_disp_pm_calls[2];
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_disp_state_calls[4];
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_fg_a520_evict;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_fg_big_defer;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_fg_cpu_runs[8];
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_rt_cpu_runs[8];
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_iccache_dirs;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_iccache_files;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_iccache_isdata;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_iccache_unlinked;
__attribute__((weak, visibility("default"))) volatile uint32_t peridot_icon_sw_injected;

__attribute__((weak, visibility("default"))) uint32_t
peridot_baseband_trace_dump(char *out, uint32_t cap) { (void)out; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_bt_crash_scan_text(char *buf, uint32_t cap) { (void)buf; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) const char *
peridot_bt_get_log(uint32_t *outLen) { if (outLen) *outLen = 0; return (const char *)0; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_bt_spatial_diag_text(char *buf, uint32_t cap) { (void)buf; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_bt_status_text(char *buf, uint32_t cap) { (void)buf; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) int
peridot_bt_trigger_scan(uint32_t durationMs) { (void)durationMs; return -1; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_hid_orient_hist_text(char *dst, uint32_t cap) { (void)dst; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_live_profile_dump(char *out, uint32_t cap) { (void)out; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) const char *
peridot_mpss_get_log(uint32_t *outLen) { if (outLen) *outLen = 0; return (const char *)0; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_mpss_status_text(char *buf, uint32_t cap) { (void)buf; (void)cap; return 0; }

__attribute__((weak, visibility("default"))) int
peridot_mpss_step(int step) { (void)step; return -1; }

__attribute__((weak, visibility("default"))) int
peridot_mpss_trigger_online(void) { return -1; }

__attribute__((weak, visibility("default"))) uint32_t
peridot_oslog_list_files(char *outBuf, uint32_t cap, char bestPaths[5][256], uint32_t bestSizes[5]) {
  (void)outBuf; (void)cap; (void)bestPaths; (void)bestSizes; return 0;
}

__attribute__((weak, visibility("default"))) int
peridot_oslog_read_chunk(const char *path, uint64_t offset, unsigned char *dst, uint32_t len, uint32_t *outGot) {
  (void)path; (void)offset; (void)dst; (void)len; if (outGot) *outGot = 0; return -1;
}

__attribute__((weak, visibility("default"))) uint32_t
peridot_sample_task_bt(void *task_ptr, void *out_ptr, uint32_t max_thr, uint64_t *out_slide) {
  (void)task_ptr; (void)out_ptr; (void)max_thr; if (out_slide) *out_slide = 0; return 0;
}

__attribute__((weak, visibility("default"))) int
peridot_user_bt_dump(char *out, uint32_t cap) { (void)out; (void)cap; return -1; }

// Weak defaults for optional PeridotUsbSerial GPU/display/touch counters.
__attribute__((weak, visibility("default"))) volatile uint32_t native_adreno_pool_chunks ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_adreno_pool_mib ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_adreno_pool_stats[8] ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_adreno_pool_status ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_adreno_pool_wc ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_gpu_idle_stats[8] ;
__attribute__((weak, visibility("default"))) volatile uint64_t native_legacy_async_copy[4] ;
__attribute__((weak, visibility("default"))) volatile uint64_t native_legacy_copy_cache[2] ;
__attribute__((weak, visibility("default"))) volatile uint64_t native_legacy_dpu_db[16] ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_touch_palm_cmd_ok ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_touch_palm_cnt ;
__attribute__((weak, visibility("default"))) volatile uint32_t native_touch_poll_ms ;
