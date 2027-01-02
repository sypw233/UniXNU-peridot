/* SPDX-License-Identifier: MIT */
/* Peridot (SM8635) P3 USB Debug Console: DWC3 High-Speed CDC-ACM Virtual Serial Port.
 *
 * Boot-arg: peridot-usb=<mode> (default 0 = off)
 *   1 = read-only hardware & SMMU SID=0x40 probe (updates HUD L8)
 *   2 = full DWC3 device-mode CDC-ACM console (streams XNU msgbufp + live status + interactive cmds)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "PeridotAudioAbi.h"

extern "C" {
int usb_snprintf(char *, size_t, const char *, ...) __asm("_snprintf");
int usb_vsnprintf(char *, size_t, const char *, va_list) __asm("_vsnprintf");
int vnode_setsize(vnode_t vp, off_t size, int ioflag, vfs_context_t ctx);
extern volatile uint32_t native_gop_ready __attribute__((weak_import));
extern volatile uint64_t native_gop_virtual __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_physical __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_bytes __attribute__((weak_import));
extern volatile uint32_t native_legacy_gop_width __attribute__((weak_import));
extern volatile uint32_t native_legacy_gop_height __attribute__((weak_import));
extern volatile uint64_t native_legacy_gop_virtual __attribute__((weak_import));
extern void native_legacy_direct_snapshot(void) __attribute__((weak_import));
extern volatile uint32_t native_legacy_snap_step __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_accepted_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_rejected_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_reason __attribute__((weak_import));
extern volatile uint64_t native_legacy_swap_timeouts __attribute__((weak_import));
extern volatile uint64_t native_legacy_early_retires __attribute__((weak_import));
extern volatile uint64_t native_legacy_early_failures __attribute__((weak_import));
extern volatile uint32_t boot_log_phase __attribute__((weak_import));
extern volatile uint32_t boot_log_phase_round __attribute__((weak_import));
extern volatile uint32_t boot_log_phase_uptime __attribute__((weak_import));
extern volatile uint32_t boot_log_phase_errors __attribute__((weak_import));
extern volatile uint32_t native_legacy_snap_diag[8] __attribute__((weak_import));
extern void native_legacy_snap_info(uint32_t outDiag[8]) __attribute__((weak_import));
extern int native_legacy_capture_rgb565(uint8_t *dst, uint32_t cap, uint32_t reqH, uint32_t *outW, uint32_t *outH, uint32_t outDiag[8]) __attribute__((weak_import));
extern int peridot_remote_touch(int down, int x, int y) __attribute__((weak_import));
extern uint32_t peridot_remote_touch_ready(void) __attribute__((weak_import));
extern int peridot_remote_button(uint32_t mask) __attribute__((weak_import));
extern volatile int32_t native_buttons_stats[10] __attribute__((weak_import));
extern volatile uint32_t peridot_buttons_hid_events __attribute__((weak_import));
extern volatile uint32_t peridot_buttons_hid_trace[4] __attribute__((weak_import));
extern volatile int32_t native_haptics_stats[10] __attribute__((weak_import));
extern volatile uint32_t native_cam_stats[24] __attribute__((weak_import));
extern unsigned boot_ui_trace_hot_rows(char rows[][120], unsigned max) __attribute__((weak_import));
extern volatile int32_t peridot_ioa2_stats[12] __attribute__((weak_import));
extern int peridot_haptics_tap(uint32_t gain, uint32_t loops) __attribute__((weak_import));
extern volatile int32_t boot_reset_wdt_stats[8] __attribute__((weak_import));
extern uint32_t peridot_remote_button_ready(void) __attribute__((weak_import));
void native_hid_hud_set_line(unsigned idx, const char *text, uint32_t bgraColor) __attribute__((weak_import));

struct UsbMsgBuf {
    int msg_magic;
    int msg_size;
    int msg_bufx;
    int msg_bufr;
    char *msg_bufc;
};
extern struct UsbMsgBuf *msgbufp __attribute__((weak_import));

/* Live telemetry symbols from existing golden f161 kernel */
extern volatile int native_gpu_addon_stage __attribute__((weak_import));
extern volatile int native_gpu_addon_status __attribute__((weak_import));
extern volatile int native_gpu_addon_files __attribute__((weak_import));
extern volatile int native_gpu_addon_written __attribute__((weak_import));
extern volatile int native_gpu_addon_same __attribute__((weak_import));
extern volatile int native_gpu_addon_failed __attribute__((weak_import));
extern volatile int native_gpu_addon_error __attribute__((weak_import));

extern volatile uint32_t native_data_persist_state __attribute__((weak_import));
extern volatile uint32_t native_data_persist_header __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt_after __attribute__((weak_import));
extern volatile uint64_t native_data_persist_pages __attribute__((weak_import));
extern volatile uint64_t native_data_persist_loaded __attribute__((weak_import));
extern volatile uint64_t native_data_persist_writes __attribute__((weak_import));

extern const char *peridot_wpss_get_log(uint32_t *outLen) __attribute__((weak_import));
extern uint32_t peridot_wpss_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_bt_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_sensor_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern const char *peridot_sensor_get_log(uint32_t *outLen) __attribute__((weak_import));
extern int peridot_sensor_reprobe(void) __attribute__((weak_import));
extern uint32_t peridot_fastrpc_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern const char *peridot_fastrpc_get_log(uint32_t *outLen) __attribute__((weak_import));
/* PERIDOT_F385_IRIS_BRINGUP: SM8635 Iris VPU30 status & log */
extern uint32_t peridot_iris_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern const char *peridot_iris_get_log(uint32_t *outLen) __attribute__((weak_import));
extern int peridot_iris_step(void) __attribute__((weak_import));
/* PERIDOT_F394_MPSS_BRINGUP: SM8635 MPSS Modem status & log */
extern uint32_t peridot_mpss_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern const char *peridot_mpss_get_log(uint32_t *outLen) __attribute__((weak_import));
extern int peridot_mpss_trigger_online(void) __attribute__((weak_import));
extern int peridot_mpss_step(int step) __attribute__((weak_import));
/* PERIDOT_F350_SENSOR_HID: HID accelerometer/gyroscope bridge telemetry */
extern volatile uint32_t native_hid_as_ok __attribute__((weak_import));
extern volatile uint32_t native_hid_gs_ok __attribute__((weak_import));
extern volatile uint32_t native_hid_as_evdrv __attribute__((weak_import));
extern volatile uint32_t native_hid_gs_evdrv __attribute__((weak_import));
extern volatile uint32_t native_hid_accel_reports __attribute__((weak_import));
extern volatile uint32_t native_hid_gyro_reports __attribute__((weak_import));
extern volatile int32_t  native_hid_last_ahr __attribute__((weak_import));
extern volatile int32_t  native_hid_last_ghr __attribute__((weak_import));
extern volatile int32_t  native_hid_last_ax __attribute__((weak_import));
extern volatile int32_t  native_hid_last_ay __attribute__((weak_import));
extern volatile int32_t  native_hid_last_az __attribute__((weak_import));
extern volatile int32_t  native_hid_last_gx __attribute__((weak_import));
extern volatile int32_t  native_hid_last_gy __attribute__((weak_import));
extern volatile int32_t  native_hid_last_gz __attribute__((weak_import));
extern volatile uint32_t native_hid_os_ok __attribute__((weak_import));
/* PERIDOT_F528_ALS_PROX_HID: ALS/Proximity/Goodix-palm telemetry weak imports */
extern volatile uint32_t native_hid_als_ok __attribute__((weak_import));
extern volatile uint32_t native_hid_als_evdrv __attribute__((weak_import));
extern volatile uint32_t native_hid_als_open __attribute__((weak_import));
extern volatile uint32_t native_hid_als_reports __attribute__((weak_import));
extern volatile uint32_t native_hid_als_ev_dispatched __attribute__((weak_import));
extern volatile int32_t  native_hid_last_alshr __attribute__((weak_import));
extern volatile uint32_t native_hid_cur_lux __attribute__((weak_import));
extern volatile uint32_t native_hid_als_ch0 __attribute__((weak_import));
extern volatile uint32_t native_hid_als_ch1 __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_ok __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_evdrv __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_open __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_mode __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_sp_cnt __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_reports __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_ev_dispatched __attribute__((weak_import));
extern volatile int32_t  native_hid_last_prxhr __attribute__((weak_import));
extern volatile uint32_t native_hid_cur_prox __attribute__((weak_import));
extern volatile uint32_t native_hid_prx_reason __attribute__((weak_import));
extern volatile uint32_t native_touch_palm __attribute__((weak_import));
extern volatile uint32_t native_touch_palm_cnt __attribute__((weak_import));
extern volatile uint32_t native_touch_palm_cmd_ok __attribute__((weak_import));
extern volatile uint32_t native_sns_als_apl __attribute__((weak_import));
extern volatile uint32_t native_hid_os_evdrv __attribute__((weak_import));
extern volatile uint32_t native_hid_as_open __attribute__((weak_import));
extern volatile uint32_t native_hid_gs_open __attribute__((weak_import));
extern volatile uint32_t native_hid_os_open __attribute__((weak_import));
extern volatile uint32_t native_hid_orient_reports __attribute__((weak_import));
extern volatile int32_t  native_hid_last_ohr __attribute__((weak_import));
extern volatile uint32_t native_hid_cur_orient __attribute__((weak_import));
extern volatile uint32_t native_hid_orient_ts_lo __attribute__((weak_import));
extern volatile uint32_t native_hid_orient_changes __attribute__((weak_import));
extern volatile uint32_t native_hid_os_ri __attribute__((weak_import));
extern volatile uint32_t native_hid_os_bi __attribute__((weak_import));
extern uint32_t peridot_hid_orient_hist_text(char *dst, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_bt_spatial_diag_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_bt_crash_scan_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_oslog_list_files(char *outBuf, uint32_t cap, char bestPaths[5][256], uint32_t bestSizes[5]) __attribute__((weak_import));
extern int peridot_oslog_read_chunk(const char *path, uint64_t offset, uint8_t *dst, uint32_t len, uint32_t *outGot) __attribute__((weak_import));
extern const char *peridot_bt_get_log(uint32_t *outLen) __attribute__((weak_import));
extern int peridot_bt_trigger_scan(uint32_t durationMs) __attribute__((weak_import));
extern uint32_t peridot_board_clock_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern volatile uint32_t peridot_iccache_dirs __attribute__((weak_import));
extern volatile uint32_t peridot_iccache_files __attribute__((weak_import));
extern volatile uint32_t peridot_iccache_isdata __attribute__((weak_import));
extern volatile uint32_t peridot_iccache_unlinked __attribute__((weak_import));
extern volatile uint32_t peridot_icon_sw_injected __attribute__((weak_import));
extern volatile uint64_t native_data_persist_syncs __attribute__((weak_import));
extern volatile uint64_t native_data_persist_errors __attribute__((weak_import));
extern volatile uint64_t native_data_persist_first_lba __attribute__((weak_import));
extern volatile uint64_t native_data_persist_present __attribute__((weak_import));

extern volatile int native_staged_apps_stage __attribute__((weak_import));
extern volatile int native_staged_apps_dirs __attribute__((weak_import));
extern volatile int native_staged_apps_files __attribute__((weak_import));
extern volatile int native_staged_apps_mib __attribute__((weak_import));
extern volatile int native_staged_apps_failed __attribute__((weak_import));
extern volatile int native_staged_apps_error __attribute__((weak_import));

struct UsbMetalDiag {
    uint32_t opens, busy, bad, closes, reports, property_reads, foreign_opens, foreign_type,
             name_reads, calls, last_selector, last_status, ext_entries, ext_selector, ext_status,
             ext_in, ext_out, tunnel_calls, probes, sel_bits[8], mb_maps, mb_calls, marks_total,
             marks[16], chk_macf, chk_res, chk_type, type_pass_lo, type_pass_hi, attach_status,
             inflight, inflight_since_calls, forced_unmaps;
    char opener[3][17];
    char reader[3][17];
    char name_reader[17];
    char starter[3][17];
    char report[64];
    char report2[64];
    uint32_t grants;
};
extern struct UsbMetalDiag native_adreno_metal_diag __attribute__((weak_import));
struct UsbAdrenoClientRecord { char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal; };
struct UsbAdrenoClientText { char name[20]; char text[64]; };
extern struct UsbAdrenoClientRecord native_adreno_client_log[24] __attribute__((weak_import));
extern struct UsbAdrenoClientText native_adreno_client_text[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_mount_fail[4] __attribute__((weak_import));
extern volatile int native_air_cache_stage __attribute__((weak_import));
extern volatile int native_air_cache_status __attribute__((weak_import));
extern void native_air_cache_dir_stats(const char *path, int *out_subdirs, int *out_files) __attribute__((weak_import));
extern volatile uint64_t native_air_cache_mac_allows __attribute__((weak_import));
extern void *native_air_cache_dir_vp __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_cache[2] __attribute__((weak_import));
extern volatile uint64_t native_legacy_async_copy[4] __attribute__((weak_import));
extern volatile uint64_t native_legacy_dpu_db[16] __attribute__((weak_import));
extern volatile uint64_t native_legacy_dfps[16] __attribute__((weak_import));
extern volatile uint32_t native_gpu_opp_info[4] __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs_reasons[9] __attribute__((weak_import));
extern void peridot_wifi_persist_stats(uint32_t out[8], char *ssidBuf, uint32_t ssidCap) __attribute__((weak_import));
extern int  peridot_wifi_join_ssid(const char *ssid, const char *pass) __attribute__((weak_import));
extern int  peridot_wifi_scan_now(void) __attribute__((weak_import));
extern void peridot_wifi_stat_line(char *buf, size_t cap) __attribute__((weak_import));
extern volatile int32_t native_adsp_stats[16] __attribute__((weak_import));
extern char native_adsp_text[96] __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile int32_t native_charger_stats[16] __attribute__((weak_import));
extern volatile int32_t native_usb_phy_stats[4] __attribute__((weak_import));
extern volatile int32_t native_wall_charger_stats[16] __attribute__((weak_import));
extern volatile int32_t native_backlight_stats[16] __attribute__((weak_import));
extern char native_backlight_text[96] __attribute__((weak_import));
/* PERIDOT_F308_SB_DIAG */
extern char peridot_sb_diag_text[160] __attribute__((weak_import));

static void fmt4cc(uint32_t v, char out[5]) {
    for (int i = 0; i < 4; ++i) {
        char c = (char)((v >> (24 - i * 8)) & 0xffu);
        out[i] = (c >= 0x20 && c < 0x7f) ? c : '.';
    }
    out[4] = 0;
}

extern volatile int32_t native_audio_stats[16] __attribute__((weak_import));
extern volatile int32_t native_audio_hw_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_audio_amp_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_audio_dsp_stats[16] __attribute__((weak_import));
extern void peridot_audioreach_trigger_tone(uint32_t duration_ms) __attribute__((weak_import));
extern void peridot_audioreach_trigger_tone_loud(uint32_t duration_ms) __attribute__((weak_import));
extern void peridot_battery_kick_refresh(void) __attribute__((weak_import));
extern uint32_t peridot_battery_vdm_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern void peridot_audioreach_dump_amps(uint16_t outL[8], uint16_t outR[8]) __attribute__((weak_import));
/* PERIDOT_F472_WCD937X */
extern void peridot_audioreach_probe_wcd937x(void) __attribute__((weak_import));
extern uint32_t peridot_audioreach_wcd_status_text(char *out, uint32_t cap) __attribute__((weak_import));
extern char native_audio_text[96] __attribute__((weak_import));
extern volatile int native_audio_hal_stage __attribute__((weak_import));
extern volatile int native_audio_hal_status __attribute__((weak_import));
extern volatile void *native_audio_diag_ptr __attribute__((weak_import));
extern uint32_t peridot_audio_log_dump(char *out, uint32_t cap) __attribute__((weak_import));
extern "C" int peridot_backlight_test_step(void) __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_state __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_rounds __attribute__((weak_import));
extern "C" volatile uint32_t boot_log_errors __attribute__((weak_import));
extern "C" const char *volatile boot_log_open_refusal __attribute__((weak_import));
extern "C" char boot_log_autoreset_text[200] __attribute__((weak_import));
extern "C" char boot_log_reset_result[120] __attribute__((weak_import));
extern "C" int boot_reset_bootloader(char *text, unsigned cap) __attribute__((weak_import));
static volatile uint32_t gUsbRebootFastbootReq = 0u;
extern "C" volatile uint32_t peridot_bl_vmm_stats[2] __attribute__((weak_import));
extern volatile uint32_t native_adreno_pool_mib __attribute__((weak_import));
extern volatile uint32_t native_adreno_pool_status __attribute__((weak_import));
extern volatile uint32_t native_adreno_pool_wc __attribute__((weak_import));
extern volatile uint32_t native_adreno_pool_chunks __attribute__((weak_import));
extern volatile uint32_t native_adreno_pool_stats[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_view_diag[6] __attribute__((weak_import));
extern volatile uint32_t native_adreno_view_kept __attribute__((weak_import));
extern volatile uint32_t native_gpu_irq[8] __attribute__((weak_import));
extern volatile uint32_t native_gpu_idle_stats[8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_wait_outer[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_fence_wait[6] __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_n __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_last __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_max __attribute__((weak_import));
extern volatile uint64_t native_legacy_copy_sum __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[16] __attribute__((weak_import));
/* f220: GOP presenter handoff counters, so the frames that leave through the GPU
 * offer path are visible; without these the DISP_COPY numbers only describe the
 * CPU copy path and the wait inside waitSwap is invisible. */
extern volatile uint64_t native_gop_gpu_offers __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_completions __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_failures __attribute__((weak_import));
extern volatile uint64_t native_gop_gpu_abandoned __attribute__((weak_import));
extern volatile uint64_t native_gop_wait_stats[7] __attribute__((weak_import));
extern volatile uint32_t native_gop_wait_reasons[4] __attribute__((weak_import));
extern unsigned native_legacy_prepare_report(char *, unsigned) __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_running __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_step[8] __attribute__((weak_import));
extern volatile uint32_t armcpu_smp_fail[8] __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_sent __attribute__((weak_import));
extern volatile uint64_t armcpu_ipi_interrupts __attribute__((weak_import));
extern volatile uint64_t armcpu_timer_interrupts __attribute__((weak_import));
extern volatile uint32_t sheng_sigp_recovered __attribute__((weak_import));
extern volatile uint32_t sheng_idle_sigp_cleared __attribute__((weak_import));
extern volatile uint32_t sheng_idle_sigp_refused __attribute__((weak_import));
extern volatile uint32_t sheng_idle_enter[8] __attribute__((weak_import));
extern volatile uint32_t sheng_idle_disallowed[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_client_stats[16][6] __attribute__((weak_import));
extern volatile uint32_t native_touch_count __attribute__((weak_import));
extern volatile uint32_t native_touch_seq __attribute__((weak_import));
extern volatile uint32_t native_touch_frames __attribute__((weak_import));
extern volatile uint32_t native_touch_valid __attribute__((weak_import));
extern volatile int native_touch_error __attribute__((weak_import));
extern volatile uint32_t native_touch_diag[16] __attribute__((weak_import));
extern volatile uint32_t native_touch_hid_reports __attribute__((weak_import));
extern volatile uint32_t native_touch_edge_install[3] __attribute__((weak_import));
extern volatile uint32_t native_touch_edge_stats[4] __attribute__((weak_import));
extern uint32_t peridot_cpufreq_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_live_profile_dump(char *out, uint32_t cap) __attribute__((weak_import));
extern int peridot_user_bt_dump(char *out, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_baseband_trace_dump(char *out, uint32_t cap) __attribute__((weak_import));
/* PERIDOT_F294_STANDBY_POWER: PM telemetry, panel DCS test & adaptive USB poll */
extern volatile uint32_t peridot_display_off __attribute__((weak_import));
extern volatile uint32_t peridot_display_off_count __attribute__((weak_import));
extern volatile uint32_t peridot_display_on_count __attribute__((weak_import));
extern volatile uint32_t peridot_panel_off_mode __attribute__((weak_import));
extern volatile uint32_t peridot_panel_dcs_stats[4] __attribute__((weak_import));
extern volatile uint32_t peridot_pm_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_touch_poll_ms __attribute__((weak_import));
extern volatile uint32_t native_battery_poll_ms __attribute__((weak_import));
extern uint32_t peridot_power_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_power_toggle_enabled(void) __attribute__((weak_import));
extern int peridot_backlight_test_dcs28_29(void) __attribute__((weak_import));
extern uint32_t peridot_backlight_toggle_panel_off_mode(void) __attribute__((weak_import));
volatile uint32_t native_usb_poll_ms = 2u;
/* PERIDOT_F295_DISP_PM_HOOK: IOMFB setPowerState counters + launchd[1] live BT in [k] */
extern volatile uint32_t peridot_disp_pm_calls[2] __attribute__((weak_import));
/* PERIDOT_F300_STANDBY_APPLY_STATE: applyStateRequest counters + BTAudioHALPlugin mask telemetry */
extern volatile uint32_t peridot_disp_state_calls[4] __attribute__((weak_import));
extern volatile int native_bt_hal_mask_rc __attribute__((weak_import));
extern volatile int native_bt_hal_mask_probe __attribute__((weak_import));
/* PERIDOT_3C12_MEM_DIAG: runtime physical memory readout */
extern "C" {
extern uint64_t gPhysBase __attribute__((weak_import));
extern uint64_t gPhysSize __attribute__((weak_import));
extern uint32_t vm_page_excluded_pages __attribute__((weak_import));
}
/* PERIDOT_F303_PHASE_B_DIAG: WCN6750 Wi-Fi PS + PSCI capability telemetry in [k] */
extern volatile uint32_t peridot_wifi_ps_stats[5] __attribute__((weak_import));
extern volatile uint32_t peridot_psci_info[2] __attribute__((weak_import));
/* PERIDOT_F305_DEEP_STANDBY_DIAG: big-core PSCI hotplug + battery updateStatus telemetry */
extern volatile uint32_t peridot_cpu_hp_stats[6] __attribute__((weak_import));
extern volatile uint32_t peridot_rt_cpu_runs[8] __attribute__((weak_import));
extern volatile uint32_t peridot_fg_cpu_runs[8] __attribute__((weak_import));
extern volatile uint32_t peridot_fg_big_defer __attribute__((weak_import)); /* PERIDOT_F366_FG_BIG_ONLY */
extern volatile uint32_t peridot_fg_a520_evict __attribute__((weak_import)); /* PERIDOT_F367_A520_AVOID_FG */
extern volatile uint32_t armcpu_psci_off_cnt __attribute__((weak_import));
extern volatile uint32_t armcpu_psci_resume_cnt __attribute__((weak_import));
extern volatile uint32_t native_battery_upd_cnt __attribute__((weak_import));
extern uint32_t peridot_cpu_hotplug_toggle(void) __attribute__((weak_import));
extern void *proc_find(int pid) __attribute__((weak_import));
extern void proc_rele(void *p) __attribute__((weak_import));
extern void *proc_task(void *p) __attribute__((weak_import));
extern uint32_t peridot_sample_task_bt(void *task_ptr, void *out_ptr, uint32_t max_thr, uint64_t *out_slide) __attribute__((weak_import));
/* PERIDOT_F296_THERMAL_SCHED: SM8635 TSENS v2 35-sensor & thermal telemetry */
extern uint32_t peridot_thermal_status_text(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_thermal_dump_all_sensors(char *buf, uint32_t cap) __attribute__((weak_import));
extern uint32_t peridot_thermal_toggle_mitigation(void) __attribute__((weak_import));

/* PERIDOT_F528_PROBE16K: read-only 8-core ID_AA64MMFR0_EL1.TGran16 probe */
typedef void (*peridot_xcall_fn_t)(void *);
unsigned int peridot_cpu_broadcast_xcall(uint32_t *synch, int self_xcall, peridot_xcall_fn_t func, void *parm)
    __asm("_cpu_broadcast_xcall") __attribute__((weak_import));
int peridot_thread_wakeup_prim(void *event, int one_thread, int result)
    __asm("_thread_wakeup_prim") __attribute__((weak_import));
int peridot_cpu_number(void)
    __asm("_cpu_number") __attribute__((weak_import));
int peridot_ml_get_max_cpu_number(void)
    __asm("_ml_get_max_cpu_number") __attribute__((weak_import));
int peridot_ml_get_cpu_count(void)
    __asm("_ml_get_cpu_count") __attribute__((weak_import));
void peridot_probe16k_xcall_cb(void *arg);

/* Public probe entry called from bsd_init */
void peridot_qcom_smmu_lock(void) __attribute__((weak_import));
void peridot_qcom_smmu_unlock(void) __attribute__((weak_import));
volatile uint32_t native_usb_serial_stats[8];
void peridot_usb_probe(void);
}

namespace {

/* SM8635 peridot hardware addresses (verified from peridot.dtb) */
constexpr uint64_t kDwc3Phys     = 0x0a600000ULL;
constexpr uint64_t kDwc3Bytes    = 0x00010000ULL;
constexpr uint64_t kQscratchPhys = 0x0a6f8800ULL;
constexpr uint64_t kQscratchBytes= 0x00001000ULL;
constexpr uint64_t kSmmuPhys     = 0x15000000ULL;
constexpr uint64_t kSmmuBytes    = 0x00100000ULL;
constexpr uint16_t kUsbSmmuSid   = 0x0040u;

/* QCOM QSCRATCH register offsets (relative to 0x0a6f8800) */
constexpr uint32_t kQsGeneralCfg = 0x0008u;
constexpr uint32_t kQsHsPhyCtrl  = 0x0010u;
constexpr uint32_t kQsSsPhyCtrl  = 0x0030u;
constexpr uint32_t kHsPhyVbusVld = (1u << 20); /* UTMI_OTG_VBUS_VALID */
constexpr uint32_t kHsPhySwSess  = (1u << 28); /* SW_SESSVLD_SEL */

/* DWC3 register offsets */
constexpr uint32_t kGctl         = 0xc110u;
constexpr uint32_t kGsnpsid      = 0xc120u;
constexpr uint32_t kGusb2phycfg0 = 0xc200u;
constexpr uint32_t kGevntAdrLo0  = 0xc400u;
constexpr uint32_t kGevntAdrHi0  = 0xc404u;
constexpr uint32_t kGevntSiz0    = 0xc408u;
constexpr uint32_t kGevntCnt0    = 0xc40cu;
constexpr uint32_t kDcfg         = 0xc700u;
constexpr uint32_t kDctl         = 0xc704u;
constexpr uint32_t kDevten       = 0xc708u;
constexpr uint32_t kDsts         = 0xc70cu;
constexpr uint32_t kDalepena     = 0xc720u;
constexpr uint32_t kDepCmdBase   = 0xc800u;

/* DWC3 commands */
constexpr uint32_t kCmdDepCfg      = 1u;
constexpr uint32_t kCmdDepXferCfg  = 2u;
constexpr uint32_t kCmdDepSetStall = 4u;
constexpr uint32_t kCmdDepStrtXfer = 6u;
constexpr uint32_t kCmdDepEndXfer  = 8u;
constexpr uint32_t kCmdDepStartCfg = 9u;
constexpr uint32_t kCmdAct         = (1u << 10);
constexpr uint32_t kCmdHiPriForce  = (1u << 11);

/* DWC3 TRB controls */
constexpr uint32_t kTrbHwo         = (1u << 0);
constexpr uint32_t kTrbLst         = (1u << 1);
constexpr uint32_t kTrbIoc         = (1u << 10);
constexpr uint32_t kTrbNormal      = (1u << 4);
constexpr uint32_t kTrbCtrlSetup   = (2u << 4);
constexpr uint32_t kTrbCtrlStatus2 = (3u << 4);
constexpr uint32_t kTrbCtrlStatus3 = (4u << 4);
constexpr uint32_t kTrbCtrlData    = (5u << 4);

/* Physical endpoint numbers */
constexpr uint32_t kEp0Out = 0u;
constexpr uint32_t kEp0In  = 1u;
constexpr uint32_t kEp1In  = 3u;  /* 0x81 CDC Notification Interrupt IN */
constexpr uint32_t kEp2Out = 4u;  /* 0x02 CDC Data Bulk OUT */
constexpr uint32_t kEp2In  = 5u;  /* 0x82 CDC Data Bulk IN */

/* DMA buffer layout (64 KiB physically contiguous) */
constexpr size_t   kDmaSize     = 65536u;
constexpr uint32_t kEvtBufOff   = 0x0000u;
constexpr uint32_t kEvtBufSize  = 1024u;  /* 256 x 4B events */
constexpr uint32_t kSetupBufOff = 0x1000u;
constexpr uint32_t kEp0DataOff  = 0x1040u;
constexpr uint32_t kEp0DataMax  = 960u;
constexpr uint32_t kTrbEp0Out   = 0x1400u;
constexpr uint32_t kTrbEp0In    = 0x1440u;
constexpr uint32_t kTrbEp2Out   = 0x14c0u;
constexpr uint32_t kTrbEp2In    = 0x1500u;
constexpr uint32_t kBulkTxOff   = 0x2000u;
constexpr uint32_t kBulkTxMax   = 4096u;
constexpr uint32_t kBulkRxOff   = 0x6000u;
constexpr uint32_t kBulkRxMax   = 512u;

struct Dwc3Trb {
    uint32_t bpl;
    uint32_t bph;
    uint32_t size;
    uint32_t ctrl;
};

struct UsbSetup {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

/* USB 2.0 High-Speed CDC-ACM Descriptors (Windows 10/11 built-in usbser.sys matches automatically) */
static const uint8_t kDevDesc[18] = {
    18, 1,              /* bLength, DEVICE */
    0x00, 0x02,         /* bcdUSB 2.00 */
    0x02, 0x02, 0x00,   /* bDeviceClass=CDC, SubClass=ACM, Protocol=0 */
    64,                 /* bMaxPacketSize0 */
    0x6b, 0x1d,         /* idVendor  0x1D6B */
    0x04, 0x01,         /* idProduct 0x0104 */
    0x00, 0x01,         /* bcdDevice 1.00 */
    1, 2, 3,            /* iManufacturer, iProduct, iSerialNumber */
    1                   /* bNumConfigurations */
};

static const uint8_t kDevQualDesc[10] = {
    10, 6,              /* bLength, DEVICE_QUALIFIER */
    0x00, 0x02,         /* bcdUSB 2.00 */
    0x02, 0x02, 0x00,
    64, 1, 0
};

static const uint8_t kCfgDesc[67] = {
    /* Configuration Descriptor (9): PERIDOT_F249_USB_CHG_COEX bMaxPower=250 (500mA) */
    9, 2, 67, 0, 2, 1, 0, 0xc0, 250,
    /* Interface 0: CDC Communication (9) */
    9, 4, 0, 0, 1, 0x02, 0x02, 0x01, 0,
    /* CDC Header Functional Descriptor (5) */
    5, 0x24, 0x00, 0x10, 0x01,
    /* CDC Call Management Functional Descriptor (5) */
    5, 0x24, 0x01, 0x00, 1,
    /* CDC ACM Functional Descriptor (4) */
    4, 0x24, 0x02, 0x02,
    /* CDC Union Functional Descriptor (5) */
    5, 0x24, 0x06, 0, 1,
    /* Endpoint 1 IN: Interrupt, MPS=16, interval=9 (7) */
    7, 5, 0x81, 0x03, 16, 0, 9,
    /* Interface 1: CDC Data (9) */
    9, 4, 1, 0, 2, 0x0a, 0x00, 0x00, 0,
    /* Endpoint 2 OUT: Bulk, MPS=512 (7) */
    7, 5, 0x02, 0x02, 0x00, 0x02, 0,
    /* Endpoint 2 IN: Bulk, MPS=512 (7) */
    7, 5, 0x82, 0x02, 0x00, 0x02, 0,
};

static const uint8_t kStrLang[4] = { 4, 3, 0x09, 0x04 };
static const char *const kStrings[4] = { nullptr, "UniXNU", "Peridot XNU Console", "peridot-p3" };

enum Ep0Phase : uint32_t {
    kEp0Setup = 0,
    kEp0DataIn,
    kEp0DataOut,
    kEp0StatusIn,
    kEp0StatusOut,
};

struct UsbConsoleState {
    uint32_t mode = 0;
    IOMemoryMap *dwcMap = nullptr;
    IOMemoryMap *qsMap = nullptr;
    IOMemoryMap *smmuMap = nullptr;
    IOBufferMemoryDescriptor *dmaDesc = nullptr;
    volatile uint8_t *dwc = nullptr;
    volatile uint8_t *qs = nullptr;
    volatile uint8_t *smmu = nullptr;
    uint8_t *dmaVirt = nullptr;
    uint64_t dmaPhys = 0;

    uint32_t snpsid = 0;
    uint32_t initDsts = 0;
    uint32_t origHsPhy = 0;
    uint32_t origGenCfg = 0;
    uint32_t liveDsts = 0;
    uint32_t liveHsPhy = 0;
    uint32_t smmuState = 0;  /* 0=none, 1=existing-bypass, 2=installed-bypass, 3=conflict, 4=no-slot, 5=no-bank */
    uint32_t smmuSlot = 0xff;
    uint32_t smmuBank = 0xff;
    uint32_t smmuSmr = 0;
    uint32_t smmuS2cr = 0;

    uint32_t evtHead = 0;
    uint32_t evtCount = 0;
    uint32_t rstCount = 0;
    uint32_t speed = 0xf;
    uint32_t configured = 0;
    uint32_t dtr = 0;
    uint32_t ep0Phase = kEp0Setup;
    bool     ep0ThreeStage = false;
    bool     ep0OutBusy = false;
    bool     ep0InBusy = false;
    uint32_t ep0OutRsc = 0;
    uint32_t ep0InRsc = 0;
    uint8_t  lineCoding[7] = { 0x00, 0xc2, 0x01, 0x00, 0x00, 0x00, 0x08 }; /* 115200 8N1 */

    bool ep2InBusy = false;
    bool ep2OutBusy = false;
    uint32_t ep2InRsc = 0;
    uint32_t ep2OutRsc = 0;
    uint32_t ep1InRsc = 0;

    uint32_t txBytes = 0;
    uint32_t rxBytes = 0;
    uint32_t txPackets = 0;
    uint32_t stage = 0; /* 1=mapped, 2=smmu, 3=reset-ok, 4=running, 5=enumerated, 9=err */
    uint32_t lastErr = 0;

    /* Ring buffer for console TX (kernel msgbufp + status snapshots + cmd replies) */
    static constexpr uint32_t kRingSize  = 131072u;
    static constexpr uint32_t kEarlySize = 65536u;
    uint8_t ring[kRingSize] = {};
    uint32_t rHead = 0;
    uint32_t rTail = 0;

    /* Early boot log latch (survives later msgbufp wrap / ENOSPC floods) */
    char earlyLog[kEarlySize] = {};
    uint32_t earlyLen = 0;
    char lineBuf[512] = {};
    uint32_t lineLen = 0;
    uint32_t enospcSuppressed = 0;
    uint32_t lastEnospcSec = 0;

    /* msgbufp tracking */
    bool bannerSent = false;
    int  msgLastIdx = -1;
    uint64_t bootAbs = 0;
    uint32_t lastHbSec = 0;
    uint32_t lastHudSec = 0;
    uint32_t lastIoSec = 0;

    /* PERIDOT_F249_USB_CHG_COEX: smart wall-charger PHY release + PC auto-attach */
    bool     phyAttached = false;
    bool     usbAlways = false;
    bool     triedThisPlug = false;
    uint32_t attachStartSec = 0;
    uint32_t detachCount = 0;
    uint32_t attachCount = 0;
    int32_t  lastChgOnline = -1;
    uint64_t plugInAbs = 0;
    uint64_t offlineSinceAbs = 0;
    uint32_t diagDumpReq = 0; /* PERIDOT_F357_OSLOG_XRAY: 1=full, 2=list-only */

    /* PERIDOT_USB_STAGE1: DWC3 link health check, soft re-attach self-heal & persistent log */
    static constexpr uint32_t kLinkLogSize = 12288u;
    bool     haveOrigRegs = false;
    bool     initialBannerSent = false;
    bool     reconnPending = false;
    bool     linkUp = false;
    bool     linkEverUp = false;
    bool     linkLogDirty = false;
    bool     linkLogSaved = false;
    int32_t  linkLogLastErr = 0;
    uint32_t linkLosses = 0;
    uint32_t linkTries = 0;
    uint32_t reattachCount = 0;
    uint32_t phyResetCount = 0;
    uint32_t txStallCount = 0;
    uint32_t manualReattachReq = 0; /* 1=soft, 2=phy-soft-reset */
    uint32_t manualReattachDelay = 0;
    uint32_t linkLogUsed = 0;
    uint32_t lastDstsBefore = 0;
    uint32_t lastDstsAfter = 0;
    uint64_t firstAttachMs = 0;
    uint64_t linkLostAtMs = 0;
    uint64_t linkNextTryMs = 0;
    uint64_t lastLinkCheckMs = 0;
    uint64_t lastLinkFlushMs = 0;
    uint64_t ep2InStartMs = 0;
    char     linkLog[kLinkLogSize] = {};

    /* PERIDOT_USB_STAGE2: framed binary channel (peridot-usb >= 3) */
    static constexpr uint32_t kCmdEscMax = 1536u;
    static constexpr uint32_t kScrMaxH = 678u;
    static constexpr uint32_t kScrMaxW = 305u;
    static constexpr uint32_t kScrMaxBytes = ((kScrMaxW * kScrMaxH * 2u) + 16383u) & ~16383u;
    static constexpr uint32_t kPflMaxBytes = 262144u;
    static constexpr uint32_t kBinPktMax = 1100u;
    uint8_t  cmdEscState = 0; /* 0=normal, 1=got NUL, 2=reading P:<cmd>\n */
    uint32_t cmdEscLen = 0;
    char     cmdEscBuf[kCmdEscMax] = {};
    bool     binYieldLog = false;
    uint8_t  binPkt[kBinPktMax] = {};
    uint32_t binPktLen = 0;
    /* Screen streamer (GSC1) */
    uint8_t *scrBuf = nullptr;
    bool     scrLive = false;
    bool     scrReq = false;
    bool     scrNoDirectSnap = false;
    bool     scrActive = false;
    bool     scrCtrlPending = false;
    uint32_t scrSnap = 0;
    uint32_t scrId = 0;
    uint32_t scrW = 0;
    uint32_t scrH = 0;
    uint32_t scrTotal = 0;
    uint32_t scrOff = 0;
    uint32_t scrCrc = 0;
    uint32_t scrMaxH = 678u;
    uint32_t scrMaxFps = 1u;
    uint64_t scrNextMs = 0;
    /* File streamer (PFL1) */
    uint8_t *pflBuf = nullptr;
    bool     pflActive = false;
    uint32_t pflId = 0;
    uint32_t pflFlags = 0;
    uint32_t pflTotal = 0;
    uint32_t pflOff = 0;
    /* Remote button lease */
    uint32_t btnMask = 0;
    uint64_t btnDeadlineMs = 0;
};

static UsbConsoleState *gUsb = nullptr;
static volatile uint32_t gUsbStarted = 0;
static volatile int32_t  gChgOnline = -1;
static volatile int32_t  gChgAdapType = 0;
static volatile int32_t  gChgRealType = 0;
static volatile uint32_t gChgSeq = 0;
static volatile uint32_t gApsdRerunHint = 0;

static inline uint32_t r32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static inline void w32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cacheClean(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(ptr) + len;
    __asm__ volatile("dsb ishst" ::: "memory");
    for (; p < e; p += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cacheInv(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(ptr) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; p < e; p += 64) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t uptimeSec(UsbConsoleState *u) {
    uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now > u->bootAbs ? (now - u->bootAbs) : 0, &ns);
    return static_cast<uint32_t>(ns / 1000000000ULL);
}
static uint64_t uptimeMs(const UsbConsoleState *u) {
    uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now > u->bootAbs ? (now - u->bootAbs) : 0, &ns);
    return ns / 1000000ULL;
}

static void usbLinkSay(UsbConsoleState *u, const char *fmt, ...) {
    if (!u || !fmt) return;
    char line[224];
    va_list ap;
    va_start(ap, fmt);
    usb_vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("peridot-usb-link: %s\n", line);
    uint64_t ms = uptimeMs(u);
    size_t need = strlen(line) + 20u;
    if (u->linkLogUsed + need >= UsbConsoleState::kLinkLogSize) {
        /* Keep newest tail half so recent disconnect/recovery events always survive */
        uint32_t cut = UsbConsoleState::kLinkLogSize / 2u;
        while (cut < u->linkLogUsed && u->linkLog[cut] != '\n') cut++;
        if (cut < u->linkLogUsed) cut++;
        if (cut < u->linkLogUsed) {
            uint32_t keep = u->linkLogUsed - cut;
            memmove(u->linkLog, u->linkLog + cut, keep);
            u->linkLogUsed = keep;
        } else {
            u->linkLogUsed = 0u;
        }
    }
    int n = usb_snprintf(u->linkLog + u->linkLogUsed,
                         UsbConsoleState::kLinkLogSize - u->linkLogUsed,
                         "%8llu %s\n", (unsigned long long)ms, line);
    if (n > 0) {
        uint32_t avail = UsbConsoleState::kLinkLogSize - u->linkLogUsed - 1u;
        u->linkLogUsed += ((uint32_t)n <= avail) ? (uint32_t)n : avail;
        u->linkLog[u->linkLogUsed] = '\0';
        u->linkLogDirty = true;
    }
}

static void usbLinkSnapshot(UsbConsoleState *u, const char *when) {
    if (!u || !u->dwc) return;
    uint32_t dctl = r32(u->dwc, kDctl);
    uint32_t dsts = r32(u->dwc, kDsts);
    uint32_t gctl = r32(u->dwc, kGctl);
    uint32_t phy2 = r32(u->dwc, kGusb2phycfg0);
    uint32_t evc  = r32(u->dwc, kGevntCnt0) & 0xfffcu;
    uint32_t ena  = r32(u->dwc, kDalepena);
    uint32_t hs   = u->qs ? r32(u->qs, kQsHsPhyCtrl) : 0u;
    uint32_t ss   = u->qs ? r32(u->qs, kQsSsPhyCtrl) : 0u;
    usbLinkSay(u, "%s: DCTL=%08x DSTS=%08x GCTL=%08x PHY2=%08x HS=%08x SS=%08x EVC=%x EN=%x c=%u d=%u txB=%u/%u r=%u e=%u",
               when, dctl, dsts, gctl, phy2, hs, ss, evc, ena,
               u->configured, u->dtr, u->ep2InBusy ? 1u : 0u, u->ep2OutBusy ? 1u : 0u,
               u->rstCount, u->evtCount);
}

static void usbLinkLogFlush(UsbConsoleState *u, bool force) {
    if (!u || !u->linkLogDirty || u->linkLogUsed == 0u) return;
    uint64_t nowMs = uptimeMs(u);
    if (!force && (nowMs < 20000ULL || nowMs < u->lastLinkFlushMs + 2000ULL)) return;
    u->lastLinkFlushMs = nowMs;
    vfs_context_t ctx = vfs_context_create(nullptr);
    if (!ctx) return;
    static const char *const kPaths[2] = {
        "/private/var/ngpu/usb-link.log",
        "/private/var/tmp/usb-link.log",
    };
    int lastErr = 0;
    for (int i = 0; i < 2; ++i) {
        vnode_t vp = NULLVP;
        int err = vnode_open(kPaths[i], O_CREAT | FWRITE | O_TRUNC, 0644, 0, &vp, ctx);
        if (err == 0 && vp) {
            (void)vnode_setsize(vp, (off_t)0, 0, ctx);
            int resid = 0;
            int werr = vn_rdwr(UIO_WRITE, vp, u->linkLog, (int)u->linkLogUsed, 0,
                               UIO_SYSSPACE, IO_NOAUTH | IO_SYNC,
                               vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
            vnode_close(vp, FWRITE, ctx);
            if (werr == 0) {
                u->linkLogDirty = false;
                u->linkLogSaved = true;
                u->linkLogLastErr = 0;
                vfs_context_rele(ctx);
                return;
            }
            lastErr = werr;
        } else {
            lastErr = err ? err : EIO;
        }
    }
    u->linkLogLastErr = lastErr;
    vfs_context_rele(ctx);
}

static bool dwc3LinkAliveSample(UsbConsoleState *u) {
    if (!u || !u->dwc || !u->phyAttached) return false;
    uint32_t before = r32(u->dwc, kDsts);
    IOSleep(3);
    uint32_t after = r32(u->dwc, kDsts);
    u->lastDstsBefore = before;
    u->lastDstsAfter = after;
    uint32_t lk = (after >> 18) & 0xfu;
    return (lk == 0u) && (((before ^ after) & 0x1fff8u) != 0u);
}


static void ringPush(UsbConsoleState *u, const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t nxt = (u->rHead + 1u) & (UsbConsoleState::kRingSize - 1u);
        if (nxt == u->rTail) {
            /* drop oldest byte to avoid blocking */
            u->rTail = (u->rTail + 1u) & (UsbConsoleState::kRingSize - 1u);
        }
        u->ring[u->rHead] = static_cast<uint8_t>(s[i]);
        u->rHead = nxt;
    }
}

static void ringStr(UsbConsoleState *u, const char *s) {
    if (s) ringPush(u, s, strlen(s));
}

static void syncUsbStats(const UsbConsoleState *u) {
    if (!u) return;
    native_usb_serial_stats[0] = u->mode;
    native_usb_serial_stats[1] = u->stage;
    native_usb_serial_stats[2] = u->snpsid;
    native_usb_serial_stats[3] =
        (u->smmuState & 0xffu) |
        ((u->smmuSlot & 0xffu) << 8) |
        ((u->smmuBank & 0xffu) << 16) |
        ((u->speed & 0xffu) << 24);
    native_usb_serial_stats[4] =
        (u->configured & 0xffu) |
        ((u->dtr & 0xffu) << 8) |
        ((u->phyAttached ? 1u : 0u) << 16) |
        ((u->bannerSent ? 1u : 0u) << 24);
    native_usb_serial_stats[5] = u->evtCount;
    native_usb_serial_stats[6] = u->txBytes;
    native_usb_serial_stats[7] = u->lastErr;
}

static void updateHudLine(UsbConsoleState *u) {
    syncUsbStats(u);
    if (!&native_hid_hud_set_line) return;
    if (u->dwc) u->liveDsts = r32(u->dwc, kDsts);
    if (u->qs)  u->liveHsPhy = r32(u->qs, kQsHsPhyCtrl);
    uint32_t lk = (u->liveDsts >> 18) & 0xfu;
    uint32_t sp = u->liveDsts & 7u;
    uint32_t vb = ((u->liveHsPhy & kHsPhySwSess) ? 2u : 0u) | ((u->liveHsPhy & kHsPhyVbusVld) ? 1u : 0u);
    char b[80];
    if (u->evtCount == 0u) {
        usb_snprintf(b, sizeof(b),
                     "USB: %04x s=%u sp=%u lk=%x vb=%u oh=%04x gc=%02x ev=0",
                     (u->snpsid >> 16) & 0xffffu, u->stage, sp, lk, vb,
                     (u->origHsPhy >> 16) & 0xffffu, u->origGenCfg & 0xffu);
    } else {
        usb_snprintf(b, sizeof(b),
                     "USB: %04x s=%u sp=%u lk=%x vb=%u r=%u c=%u d=%u ev=%u tx=%u",
                     (u->snpsid >> 16) & 0xffffu, u->stage, sp, lk, vb,
                     u->rstCount, u->configured, u->dtr, u->evtCount, u->txBytes);
    }
    uint32_t col = (u->configured && u->dtr) ? 0xFF40FF60u
                 : (u->configured ? 0xFF00D8FFu
                 : (u->evtCount > 0 ? 0xFFFFE040u : 0xFFFF8040u));
    native_hid_hud_set_line(8, b, col);
}

struct UsbAppsSmmuGuard {
    bool locked = false;
    UsbAppsSmmuGuard() {
        if (&peridot_qcom_smmu_lock) {
            peridot_qcom_smmu_lock();
            locked = true;
        }
    }
    ~UsbAppsSmmuGuard() {
        if (locked && &peridot_qcom_smmu_unlock) {
            peridot_qcom_smmu_unlock();
        }
    }
};

static bool setupUsbSmmu(UsbConsoleState *u, bool writeAllowed) {
    UsbAppsSmmuGuard smmuGuard;
    if (!u->smmu) { u->smmuState = 9; return false; }
    uint32_t idr0 = r32(u->smmu, 0x20);
    uint32_t idr1 = r32(u->smmu, 0x24);
    uint32_t count = idr0 & 0xffu;
    uint32_t banks = idr1 & 0xffu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (count > 128u) count = 128u;
    if (!count || banks < 2u || banks > 128u || pages > 128u) {
        u->smmuState = 8;
        return false;
    }

    uint32_t freeSlot = 0xffffffffu;
    uint32_t usedBanksLo = 0, usedBanksHi = 0; /* track up to 64 banks, plus loop check */
    (void)usedBanksLo; (void)usedBanksHi;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t smr = r32(u->smmu, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) {
            if (freeSlot == 0xffffffffu) freeSlot = i;
            continue;
        }
        uint32_t s2cr = r32(u->smmu, 0xc00u + 4u * i);
        uint32_t mask = (smr >> 16) & 0x7fffu;
        bool match = (((smr ^ kUsbSmmuSid) & 0xffffu & ~mask) == 0u);
        if (match) {
            u->smmuSlot = i;
            u->smmuSmr = smr;
            u->smmuS2cr = s2cr;
            uint32_t s2type = (s2cr >> 16) & 3u;
            if (s2type == 1u) {
                /* S2CR bypass directly */
                u->smmuState = 1;
                u->smmuBank = 0xfe;
                return true;
            }
            if (s2type == 0u) {
                uint32_t bank = s2cr & 0xffu;
                u->smmuBank = bank;
                if (bank < banks) {
                    uint32_t sctlr = r32(u->smmu, (pages + bank) * 4096u);
                    if ((sctlr & 1u) == 0u) {
                        /* Existing stage-1 bypass context bank (just like SM8635 UFS!) */
                        u->smmuState = 1;
                        return true;
                    }
                }
            }
            u->smmuState = 3; /* existing non-bypass mapping */
            return false;
        }
    }

    if (!writeAllowed) {
        u->smmuState = 6; /* unmapped (RO probe) */
        u->smmuSlot = freeSlot & 0xffu;
        return false;
    }
    if (freeSlot == 0xffffffffu) {
        u->smmuState = 4;
        return false;
    }

    /* Find a free context bank from top down (avoiding any bank referenced by any SMR) */
    uint32_t chosenBank = 0xffffffffu;
    for (int b = static_cast<int>(banks) - 1; b >= 1; --b) {
        bool inUse = false;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t smr = r32(u->smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            uint32_t s2cr = r32(u->smmu, 0xc00u + 4u * i);
            if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xffu) == static_cast<uint32_t>(b)) {
                inUse = true;
                break;
            }
        }
        if (inUse) continue;
        uint32_t sctlr = r32(u->smmu, (pages + static_cast<uint32_t>(b)) * 4096u);
        if (sctlr & 1u) continue;
        chosenBank = static_cast<uint32_t>(b);
        break;
    }
    if (chosenBank == 0xffffffffu) {
        u->smmuState = 5;
        return false;
    }

    /* Program clean AArch64 bypass context bank + SMR for SID=0x40 (same recipe as ShengUfs) */
    w32(u->smmu, 0x1000u + 4u * chosenBank, 0x00010000u); /* CBAR: S1 bypass */
    w32(u->smmu, 0x1800u + 4u * chosenBank, 0x00000001u); /* CBA2R: AArch64 */
    w32(u->smmu, (pages + chosenBank) * 4096u, 0x00000000u); /* SCTLR: M=0 bypass */
    w32(u->smmu, 0xc00u + 4u * freeSlot, chosenBank);     /* S2CR: type=0, cbndx=chosenBank */
    w32(u->smmu, 0x800u + 4u * freeSlot, 0x80000000u | kUsbSmmuSid);
    u->smmuSlot = freeSlot;
    u->smmuBank = chosenBank;
    u->smmuSmr = r32(u->smmu, 0x800u + 4u * freeSlot);
    u->smmuS2cr = r32(u->smmu, 0xc00u + 4u * freeSlot);
    u->smmuState = 2;
    return true;
}

static bool dwcEpCmd(UsbConsoleState *u, uint32_t ep, uint32_t cmd,
                     uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *outCmd = nullptr) {
    uint32_t base = kDepCmdBase + ep * 0x10u;
    w32(u->dwc, base + 0x00u, p2);
    w32(u->dwc, base + 0x04u, p1);
    w32(u->dwc, base + 0x08u, p0);
    w32(u->dwc, base + 0x0cu, cmd | kCmdAct);
    for (uint32_t i = 0; i < 50000u; ++i) {
        uint32_t v = r32(u->dwc, base + 0x0cu);
        if (!(v & kCmdAct)) {
            if (outCmd) *outCmd = v;
            return ((v >> 12) & 0xfu) == 0u;
        }
        IODelay(2);
    }
    u->lastErr = 0x1000u | (ep << 4) | (cmd & 0xfu);
    return false;
}

static bool dwcStartTrb(UsbConsoleState *u, uint32_t ep, uint32_t trbOff,
                        uint64_t bufPhys, uint32_t len, uint32_t trbCtrl, uint32_t *rscOut = nullptr) {
    Dwc3Trb *trb = reinterpret_cast<Dwc3Trb *>(u->dmaVirt + trbOff);
    trb->bpl = static_cast<uint32_t>(bufPhys & 0xffffffffULL);
    trb->bph = static_cast<uint32_t>(bufPhys >> 32);
    trb->size = len & 0x00ffffffu;
    trb->ctrl = trbCtrl | kTrbHwo | kTrbLst | kTrbIoc;
    cacheClean(trb, sizeof(Dwc3Trb));
    uint64_t trbPhys = u->dmaPhys + trbOff;
    uint32_t res = 0;
    bool ok = dwcEpCmd(u, ep, kCmdDepStrtXfer,
                       static_cast<uint32_t>(trbPhys >> 32),
                       static_cast<uint32_t>(trbPhys & 0xffffffffULL), 0, &res);
    if (ok && rscOut) *rscOut = (res >> 16) & 0x7fu;
    return ok;
}

static void dwcEndXfer(UsbConsoleState *u, uint32_t ep, uint32_t rsc) {
    if (!rsc) return;
    dwcEpCmd(u, ep, kCmdDepEndXfer | kCmdHiPriForce | (rsc << 16), 0, 0, 0);
}

static void ep0ArmSetup(UsbConsoleState *u) {
    u->ep0Phase = kEp0Setup;
    u->ep0ThreeStage = false;
    u->ep0OutBusy = dwcStartTrb(u, kEp0Out, kTrbEp0Out, u->dmaPhys + kSetupBufOff, 8u, kTrbCtrlSetup, &u->ep0OutRsc);
}

static void ep0SendData(UsbConsoleState *u, const void *data, uint32_t len, uint32_t reqLen) {
    if (len > reqLen) len = reqLen;
    if (len > kEp0DataMax) len = kEp0DataMax;
    if (len && data) memcpy(u->dmaVirt + kEp0DataOff, data, len);
    cacheClean(u->dmaVirt + kEp0DataOff, len ? len : 64u);
    u->ep0ThreeStage = true;
    u->ep0Phase = kEp0DataIn;
    u->ep0InBusy = dwcStartTrb(u, kEp0In, kTrbEp0In, u->dmaPhys + kEp0DataOff, len, kTrbCtrlData, &u->ep0InRsc);
}

static void ep0Stall(UsbConsoleState *u) {
    dwcEpCmd(u, kEp0Out, kCmdDepSetStall, 0, 0, 0);
    ep0ArmSetup(u);
}

static void ep2ArmRx(UsbConsoleState *u) {
    if (!u->configured || u->ep2OutBusy) return;
    u->ep2OutBusy = dwcStartTrb(u, kEp2Out, kTrbEp2Out, u->dmaPhys + kBulkRxOff,
                                kBulkRxMax, kTrbNormal, &u->ep2OutRsc);
}

static void stage2Disconnect(UsbConsoleState *u);
static void configureDataEndpoints(UsbConsoleState *u, bool enable) {
    if (!enable) {
        stage2Disconnect(u);
        if (u->ep2InBusy)  { dwcEndXfer(u, kEp2In, u->ep2InRsc);   u->ep2InBusy = false;  u->ep2InRsc = 0; }
        if (u->ep2OutBusy) { dwcEndXfer(u, kEp2Out, u->ep2OutRsc); u->ep2OutBusy = false; u->ep2OutRsc = 0; }
        w32(u->dwc, kDalepena, (1u << kEp0Out) | (1u << kEp0In));
        u->configured = 0;
        u->dtr = 0;
        return;
    }
    /* Start configuration for non-EP0 endpoints (XferRscIdx = 2) */
    dwcEpCmd(u, kEp0Out, kCmdDepStartCfg | (2u << 16), 0, 0, 0);

    /* EP1 IN (0x81, phys 3): Interrupt, MPS=16, FIFO=1 */
    uint32_t p0_ep1 = (3u << 1) | (16u << 3) | (1u << 17);
    uint32_t p1_ep1 = (1u << 8) | (kEp1In << 25);
    dwcEpCmd(u, kEp1In, kCmdDepCfg, p0_ep1, p1_ep1, 0);
    dwcEpCmd(u, kEp1In, kCmdDepXferCfg, 1u, 0, 0);

    /* EP2 OUT (0x02, phys 4): Bulk, MPS=512, FIFO=0 */
    uint32_t p0_ep2o = (2u << 1) | (512u << 3);
    uint32_t p1_ep2o = (1u << 8) | (kEp2Out << 25);
    dwcEpCmd(u, kEp2Out, kCmdDepCfg, p0_ep2o, p1_ep2o, 0);
    dwcEpCmd(u, kEp2Out, kCmdDepXferCfg, 1u, 0, 0);

    /* EP2 IN (0x82, phys 5): Bulk, MPS=512, FIFO=2 */
    uint32_t p0_ep2i = (2u << 1) | (512u << 3) | (2u << 17);
    uint32_t p1_ep2i = (1u << 8) | (kEp2In << 25);
    dwcEpCmd(u, kEp2In, kCmdDepCfg, p0_ep2i, p1_ep2i, 0);
    dwcEpCmd(u, kEp2In, kCmdDepXferCfg, 1u, 0, 0);

    w32(u->dwc, kDalepena, (1u << kEp0Out) | (1u << kEp0In) | (1u << kEp1In) | (1u << kEp2Out) | (1u << kEp2In));
    u->ep2InBusy = false;
    u->ep2OutBusy = false;
    u->configured = 1;
    u->stage = 5;
    ep2ArmRx(u);
}

static void handleSetup(UsbConsoleState *u) {
    cacheInv(u->dmaVirt + kSetupBufOff, 64u);
    UsbSetup s;
    memcpy(&s, u->dmaVirt + kSetupBufOff, sizeof(s));

    uint8_t type = s.bmRequestType & 0x60u;
    if (type == 0x00u) {
        /* Standard USB Device/Interface/Endpoint requests */
        switch (s.bRequest) {
        case 0x06u: { /* GET_DESCRIPTOR */
            uint8_t dtype = static_cast<uint8_t>(s.wValue >> 8);
            uint8_t didx  = static_cast<uint8_t>(s.wValue & 0xffu);
            if (dtype == 1u) {
                ep0SendData(u, kDevDesc, sizeof(kDevDesc), s.wLength);
                return;
            }
            if (dtype == 2u) {
                ep0SendData(u, kCfgDesc, sizeof(kCfgDesc), s.wLength);
                return;
            }
            if (dtype == 6u) {
                ep0SendData(u, kDevQualDesc, sizeof(kDevQualDesc), s.wLength);
                return;
            }
            if (dtype == 3u) {
                if (didx == 0u) {
                    ep0SendData(u, kStrLang, sizeof(kStrLang), s.wLength);
                    return;
                }
                if (didx <= 3u && kStrings[didx]) {
                    const char *str = kStrings[didx];
                    uint8_t buf[64];
                    uint32_t sl = static_cast<uint32_t>(strlen(str));
                    if (sl > 30u) sl = 30u;
                    buf[0] = static_cast<uint8_t>(2u + sl * 2u);
                    buf[1] = 3u;
                    for (uint32_t i = 0; i < sl; ++i) {
                        buf[2u + i * 2u] = static_cast<uint8_t>(str[i]);
                        buf[3u + i * 2u] = 0u;
                    }
                    ep0SendData(u, buf, buf[0], s.wLength);
                    return;
                }
            }
            ep0Stall(u);
            return;
        }
        case 0x05u: { /* SET_ADDRESS */
            uint32_t dcfg = r32(u->dwc, kDcfg);
            dcfg = (dcfg & ~(0x7fu << 3)) | ((static_cast<uint32_t>(s.wValue) & 0x7fu) << 3);
            w32(u->dwc, kDcfg, dcfg);
            u->ep0ThreeStage = false;
            u->ep0Phase = kEp0StatusIn;
            return;
        }
        case 0x09u: { /* SET_CONFIGURATION */
            configureDataEndpoints(u, (s.wValue & 0xffu) != 0u);
            u->ep0ThreeStage = false;
            u->ep0Phase = kEp0StatusIn;
            return;
        }
        case 0x08u: { /* GET_CONFIGURATION */
            uint8_t c = static_cast<uint8_t>(u->configured ? 1u : 0u);
            ep0SendData(u, &c, 1u, s.wLength);
            return;
        }
        case 0x00u: { /* GET_STATUS */
            uint8_t st[2] = { (s.bmRequestType == 0x80u) ? static_cast<uint8_t>(1u) : static_cast<uint8_t>(0u), 0u };
            ep0SendData(u, st, 2u, s.wLength);
            return;
        }
        case 0x01u:   /* CLEAR_FEATURE */
        case 0x03u:   /* SET_FEATURE */
        case 0x0bu: { /* SET_INTERFACE */
            u->ep0ThreeStage = false;
            u->ep0Phase = kEp0StatusIn;
            return;
        }
        case 0x0au: { /* GET_INTERFACE */
            uint8_t alt = 0;
            ep0SendData(u, &alt, 1u, s.wLength);
            return;
        }
        default:
            ep0Stall(u);
            return;
        }
    } else if (type == 0x20u) {
        /* CDC-ACM Class requests */
        switch (s.bRequest) {
        case 0x20u: { /* SET_LINE_CODING (7 bytes OUT) */
            /* DWC3 requires EP0 Control Data OUT TRB length rounded up to MaxPacketSize (64B) */
            u->ep0ThreeStage = true;
            u->ep0Phase = kEp0DataOut;
            u->ep0OutBusy = dwcStartTrb(u, kEp0Out, kTrbEp0Out, u->dmaPhys + kEp0DataOff, 64u, kTrbCtrlData, &u->ep0OutRsc);
            return;
        }
        case 0x21u: { /* GET_LINE_CODING (7 bytes IN) */
            ep0SendData(u, u->lineCoding, 7u, s.wLength);
            return;
        }
        case 0x22u: { /* SET_CONTROL_LINE_STATE (DTR = bit 0, RTS = bit 1) */
            u->dtr = (s.wValue & 1u) ? 1u : 0u;
            u->ep0ThreeStage = false;
            u->ep0Phase = kEp0StatusIn;
            return;
        }
        case 0x23u: { /* SEND_BREAK */
            u->ep0ThreeStage = false;
            u->ep0Phase = kEp0StatusIn;
            return;
        }
        default:
            ep0Stall(u);
            return;
        }
    }
    ep0Stall(u);
}

/* BEGIN_PROBE16K_PURE */
struct Probe16kCore {
    uint64_t midr;
    uint64_t mpidr;
    uint64_t mmfr0;
    uint64_t mmfr1;
    uint64_t mmfr2;
    uint64_t tcr;
    uint64_t sctlr;
    uint64_t curEl;
    uint32_t seen;
    uint32_t live;
    uint32_t hits;
};

struct Probe16kState {
    uint32_t sync;
    uint32_t busy;
    uint32_t scanCount;
    uint32_t maxCpu;
    uint32_t cpuCount;
    uint32_t lastXcallRet;
    uint32_t fallbackLocal;
    uint32_t liveMask;
    Probe16kCore cores[16];
};

static inline uint32_t probe16kClampN(uint32_t n) {
    if (n == 0u) return 1u;
    if (n > 16u) return 16u;
    return n;
}

static inline uint32_t probe16kTGran16(uint64_t mmfr0) {
    return static_cast<uint32_t>((mmfr0 >> 20) & 0xfu);
}

static inline uint32_t probe16kTGran16_2(uint64_t mmfr0) {
    return static_cast<uint32_t>((mmfr0 >> 32) & 0xfu);
}

static inline uint32_t probe16kTGran4(uint64_t mmfr0) {
    return static_cast<uint32_t>((mmfr0 >> 24) & 0xfu);
}

static inline uint32_t probe16kTGran64(uint64_t mmfr0) {
    return static_cast<uint32_t>((mmfr0 >> 16) & 0xfu);
}

static inline uint32_t probe16kPARange(uint64_t mmfr0) {
    return static_cast<uint32_t>(mmfr0 & 0xfu);
}

static inline uint32_t probe16kAsidBits(uint64_t mmfr0) {
    return static_cast<uint32_t>((mmfr0 >> 4) & 0xfu);
}

static inline uint32_t probe16kCurEl(uint64_t curEl) {
    return static_cast<uint32_t>((curEl >> 2) & 0x3u);
}

static inline const char *probe16kTg0Str(uint64_t tcr) {
    switch ((tcr >> 14) & 0x3u) {
        case 0u: return "4K";
        case 1u: return "64K";
        case 2u: return "16K";
        default: return "rsvd";
    }
}

static inline const char *probe16kTg1Str(uint64_t tcr) {
    switch ((tcr >> 30) & 0x3u) {
        case 1u: return "16K";
        case 2u: return "4K";
        case 3u: return "64K";
        default: return "rsvd";
    }
}

static inline bool probe16kTg16Supported(uint32_t tg16) {
    return tg16 == 1u || tg16 == 2u;
}

static inline const char *probe16kSummaryVerdict(const Probe16kState *st, uint32_t *outSeen, uint32_t *outAllOk) {
    uint32_t n = probe16kClampN(st->maxCpu ? st->maxCpu : 8u);
    uint32_t seenCount = 0u;
    uint32_t failCount = 0u;
    for (uint32_t c = 0u; c < n; ++c) {
        if (st->cores[c].seen != 0u) {
            seenCount++;
            if (!probe16kTg16Supported(probe16kTGran16(st->cores[c].mmfr0))) {
                failCount++;
            }
        }
    }
    if (outSeen) *outSeen = seenCount;
    bool allOk = (seenCount == n && n >= 8u && failCount == 0u);
    if (outAllOk) *outAllOk = allOk ? 1u : 0u;
    if (failCount != 0u) return "FAIL";
    if (allOk) return "PASS";
    return "PARTIAL";
}
/* END_PROBE16K_PURE */

static Probe16kState *gProbe16k;

static Probe16kState *probe16kEnsureState(void) {
    Probe16kState *st = __atomic_load_n(&gProbe16k, __ATOMIC_ACQUIRE);
    if (!st) {
        st = static_cast<Probe16kState *>(IOMallocZero(sizeof(Probe16kState)));
        if (st) __atomic_store_n(&gProbe16k, st, __ATOMIC_RELEASE);
    }
    return st;
}

static void probe16kReadLocal(Probe16kState *st) {
    if (!st) return;
    int cid = peridot_cpu_number ? peridot_cpu_number() : 0;
    if (cid < 0 || cid >= 16) return;
    uint64_t midr = 0, mpidr = 0, mmfr0 = 0, mmfr1 = 0, mmfr2 = 0, tcr = 0, sctlr = 0, curEl = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
    __asm__ volatile("mrs %0, S3_0_C0_C7_2" : "=r"(mmfr2));
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(curEl));
    Probe16kCore &dst = st->cores[cid];
    dst.midr = midr;
    dst.mpidr = mpidr;
    dst.mmfr0 = mmfr0;
    dst.mmfr1 = mmfr1;
    dst.mmfr2 = mmfr2;
    dst.tcr = tcr;
    dst.sctlr = sctlr;
    dst.curEl = curEl;
    dst.live = 1u;
    dst.hits++;
    __atomic_store_n(&dst.seen, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_or(&st->liveMask, (1u << static_cast<uint32_t>(cid)), __ATOMIC_RELEASE);
}

} /* namespace */

extern "C" void peridot_probe16k_xcall_cb(void *arg) {
    Probe16kState *st = static_cast<Probe16kState *>(arg);
    if (!st) return;
    probe16kReadLocal(st);
    if (__atomic_sub_fetch(&st->sync, 1u, __ATOMIC_ACQ_REL) == 0u) {
        if (peridot_thread_wakeup_prim) {
            (void)peridot_thread_wakeup_prim(&st->sync, 0, 0);
        }
    }
}

namespace {

static uint32_t probe16kSeenCount(void) {
    Probe16kState *st = __atomic_load_n(&gProbe16k, __ATOMIC_ACQUIRE);
    if (!st) return 0u;
    uint32_t n = probe16kClampN(st->maxCpu ? st->maxCpu : 8u);
    uint32_t seen = 0u;
    for (uint32_t c = 0u; c < n; ++c) {
        if (__atomic_load_n(&st->cores[c].seen, __ATOMIC_ACQUIRE) != 0u) {
            seen++;
        }
    }
    return seen;
}

static void probe16kFormatSummary(const Probe16kState *st, char *buf, size_t cap) {
    if (!st) {
        usb_snprintf(buf, cap, "PROBE16K-f528: unallocated");
        return;
    }
    uint32_t n = probe16kClampN(st->maxCpu ? st->maxCpu : 8u);
    uint32_t seenCount = 0u, allOk = 0u;
    const char *verdict = probe16kSummaryVerdict(st, &seenCount, &allOk);
    char tg16Buf[64];
    char tg16_2Buf[64];
    size_t p1 = 0u, p2 = 0u;
    tg16Buf[0] = '\0';
    tg16_2Buf[0] = '\0';
    uint32_t firstSeen = 0u;
    uint32_t hasFirst = 0u;
    for (uint32_t c = 0u; c < n; ++c) {
        const Probe16kCore &k = st->cores[c];
        if (c > 0u && p1 + 1u < sizeof(tg16Buf)) { tg16Buf[p1++] = ','; tg16Buf[p1] = '\0'; }
        if (c > 0u && p2 + 1u < sizeof(tg16_2Buf)) { tg16_2Buf[p2++] = ','; tg16_2Buf[p2] = '\0'; }
        if (k.seen != 0u) {
            if (!hasFirst) { firstSeen = c; hasFirst = 1u; }
            int w1 = usb_snprintf(tg16Buf + p1, sizeof(tg16Buf) - p1, "%u", probe16kTGran16(k.mmfr0));
            if (w1 > 0 && static_cast<size_t>(w1) < sizeof(tg16Buf) - p1) p1 += static_cast<size_t>(w1);
            int w2 = usb_snprintf(tg16_2Buf + p2, sizeof(tg16_2Buf) - p2, "%u", probe16kTGran16_2(k.mmfr0));
            if (w2 > 0 && static_cast<size_t>(w2) < sizeof(tg16_2Buf) - p2) p2 += static_cast<size_t>(w2);
        } else {
            if (p1 + 1u < sizeof(tg16Buf)) { tg16Buf[p1++] = '?'; tg16Buf[p1] = '\0'; }
            if (p2 + 1u < sizeof(tg16_2Buf)) { tg16_2Buf[p2++] = '?'; tg16_2Buf[p2] = '\0'; }
        }
    }
    const Probe16kCore &ref = st->cores[firstSeen];
    uint32_t curEl = hasFirst ? probe16kCurEl(ref.curEl) : 0u;
    const char *tg0 = hasFirst ? probe16kTg0Str(ref.tcr) : "?";
    const char *tg1 = hasFirst ? probe16kTg1Str(ref.tcr) : "?";
    usb_snprintf(buf, cap,
                 "PROBE16K-f528: cores=%u/%u liveMask=0x%x allTGran16=%u(%s) tg16=[%s] tg16_2=[%s] EL=%u curTG0=%s curTG1=%s scans=%u xcall=%u fb=%u",
                 seenCount, n, st->liveMask, allOk, verdict,
                 tg16Buf, tg16_2Buf, curEl, tg0, tg1,
                 st->scanCount, st->lastXcallRet, st->fallbackLocal);
}

static void probe16kFormatCore(const Probe16kState *st, uint32_t c, char *buf, size_t cap) {
    const Probe16kCore &k = st->cores[c];
    usb_snprintf(buf, cap,
                 "PROBE16K cpu=%u seen=%u live=%u EL=%u MIDR=0x%08x MPIDR=0x%016llx MMFR0=0x%016llx(TG16=%u TG16_2=%u TG4=%u TG64=%u PAR=%u ASID=%u) MMFR1=0x%016llx MMFR2=0x%016llx TCR=0x%016llx(TG0=%s TG1=%s IPS=%u) SCTLR=0x%016llx",
                 c, k.seen, k.live, probe16kCurEl(k.curEl),
                 static_cast<unsigned>(k.midr & 0xffffffffu),
                 static_cast<unsigned long long>(k.mpidr),
                 static_cast<unsigned long long>(k.mmfr0),
                 probe16kTGran16(k.mmfr0), probe16kTGran16_2(k.mmfr0),
                 probe16kTGran4(k.mmfr0), probe16kTGran64(k.mmfr0),
                 probe16kPARange(k.mmfr0), probe16kAsidBits(k.mmfr0),
                 static_cast<unsigned long long>(k.mmfr1),
                 static_cast<unsigned long long>(k.mmfr2),
                 static_cast<unsigned long long>(k.tcr),
                 probe16kTg0Str(k.tcr), probe16kTg1Str(k.tcr),
                 static_cast<unsigned>((k.tcr >> 32) & 0x7u),
                 static_cast<unsigned long long>(k.sctlr));
}

static void runProbe16k(bool logToKernel) {
    Probe16kState *st = probe16kEnsureState();
    if (!st) return;
    if (__atomic_exchange_n(&st->busy, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    int maxId = peridot_ml_get_max_cpu_number ? peridot_ml_get_max_cpu_number() : 7;
    if (maxId < 0) maxId = 0;
    if (maxId > 15) maxId = 15;
    uint32_t maxCpu = static_cast<uint32_t>(maxId + 1);
    st->maxCpu = maxCpu;
    st->cpuCount = peridot_ml_get_cpu_count ? static_cast<uint32_t>(peridot_ml_get_cpu_count()) : maxCpu;
    for (uint32_t c = 0u; c < 16u; ++c) {
        st->cores[c].live = 0u;
    }
    __atomic_store_n(&st->liveMask, 0u, __ATOMIC_RELEASE);
    if (peridot_cpu_broadcast_xcall && peridot_thread_wakeup_prim) {
        st->fallbackLocal = 0u;
        st->lastXcallRet = peridot_cpu_broadcast_xcall(
            &st->sync, 1, peridot_probe16k_xcall_cb, st);
    } else {
        st->fallbackLocal = 1u;
        st->lastXcallRet = 0u;
        probe16kReadLocal(st);
    }
    st->scanCount++;
    __atomic_store_n(&st->busy, 0u, __ATOMIC_RELEASE);

    if (logToKernel) {
        char line[320];
        probe16kFormatSummary(st, line, sizeof(line));
        printf("%s\n", line);
        uint32_t n = probe16kClampN(st->maxCpu);
        for (uint32_t c = 0u; c < n; ++c) {
            if (st->cores[c].seen != 0u) {
                probe16kFormatCore(st, c, line, sizeof(line));
                printf("%s\n", line);
            }
        }
    }
}

static void emitProbe16kSummary(UsbConsoleState *u, const char *tag) {
    Probe16kState *st = __atomic_load_n(&gProbe16k, __ATOMIC_ACQUIRE);
    char line[320];
    probe16kFormatSummary(st, line, sizeof(line));
    if (tag && tag[0] != '\0') {
        ringStr(u, "["); ringStr(u, tag); ringStr(u, "] ");
    }
    ringStr(u, line);
    ringStr(u, "\r\n");
}

static void emitProbe16kFull(UsbConsoleState *u) {
    Probe16kState *st = __atomic_load_n(&gProbe16k, __ATOMIC_ACQUIRE);
    char line[320];
    probe16kFormatSummary(st, line, sizeof(line));
    ringStr(u, "\r\n");
    ringStr(u, line);
    ringStr(u, "\r\n");
    if (!st) return;
    uint32_t n = probe16kClampN(st->maxCpu ? st->maxCpu : 8u);
    for (uint32_t c = 0u; c < n; ++c) {
        probe16kFormatCore(st, c, line, sizeof(line));
        ringStr(u, line);
        ringStr(u, "\r\n");
    }
}

static void emitStatusSnapshot(UsbConsoleState *u, const char *tag) {
    char line[256];
    uint32_t up = uptimeSec(u);
    int stg = &native_gpu_addon_stage ? native_gpu_addon_stage : -9;
    int st  = &native_gpu_addon_status ? native_gpu_addon_status : -9;
    int nf  = &native_gpu_addon_files ? native_gpu_addon_files : -9;
    int wr  = &native_gpu_addon_written ? native_gpu_addon_written : -9;
    int sm  = &native_gpu_addon_same ? native_gpu_addon_same : -9;
    int fl  = &native_gpu_addon_failed ? native_gpu_addon_failed : -9;
    int er  = &native_gpu_addon_error ? native_gpu_addon_error : -9;
    usb_snprintf(line, sizeof(line),
                 "[%s t=%us] ADDON(stg=%d st=%d f=%d wr=%d sm=%d fl=%d er=%d)\r\n",
                 tag, up, stg, st, nf, wr, sm, fl, er);
    ringStr(u, line);

    if (&boot_log_state) {
        const char *ref = (&boot_log_open_refusal && boot_log_open_refusal) ? boot_log_open_refusal : "-";
        const char *ar = (&boot_log_autoreset_text && boot_log_autoreset_text[0]) ? boot_log_autoreset_text : "-";
        const char *rr = (&boot_log_reset_result && boot_log_reset_result[0]) ? boot_log_reset_result : "-";
        usb_snprintf(line, sizeof(line),
                     "[%s] BOOTLOG(st=%u r=%u er=%u ph=%u/%u/%u/%u ref=%s ar=%s rst=%s)\r\n",
                     tag, boot_log_state,
                     &boot_log_rounds ? boot_log_rounds : 0u,
                     &boot_log_errors ? boot_log_errors : 0u,
                     &boot_log_phase ? boot_log_phase : 0u,
                     &boot_log_phase_round ? boot_log_phase_round : 0u,
                     &boot_log_phase_uptime ? boot_log_phase_uptime : 0u,
                     &boot_log_phase_errors ? boot_log_phase_errors : 0u,
                     ref, ar, rr);
        ringStr(u, line);
    }
    usb_snprintf(line, sizeof(line),
                 "[%s] USBLINK(up=%u ever=%u loss=%u try=%u re=%u phy=%u txst=%u lk=%x df=%u log=%uB sav=%u er=%d)\r\n",
                 tag, u->linkUp ? 1u : 0u, u->linkEverUp ? 1u : 0u,
                 u->linkLosses, u->linkTries, u->reattachCount, u->phyResetCount,
                 u->txStallCount, (u->lastDstsAfter >> 18) & 0xfu,
                 ((u->lastDstsBefore ^ u->lastDstsAfter) & 0x1fff8u) ? 1u : 0u,
                 u->linkLogUsed, u->linkLogSaved ? 1u : 0u, (int)u->linkLogLastErr);
    ringStr(u, line);
    if (&native_data_persist_state) {
        usb_snprintf(line, sizeof(line),
                     "[%s t=%us] DATA(st=%u hdr=%u gpt=%x/%x lba=0x%llx pages=%llu pr=%llu wr=%llu sy=%llu ld=%llu er=%llu)\r\n",
                     tag, up,
                     native_data_persist_state,
                     &native_data_persist_header ? native_data_persist_header : 9u,
                     &native_data_persist_gpt ? native_data_persist_gpt : 0xffu,
                     &native_data_persist_gpt_after ? native_data_persist_gpt_after : 0xffu,
                     &native_data_persist_first_lba ? (unsigned long long)native_data_persist_first_lba : 0ULL,
                     &native_data_persist_pages ? (unsigned long long)native_data_persist_pages : 0ULL,
                     &native_data_persist_present ? (unsigned long long)native_data_persist_present : 0ULL,
                     &native_data_persist_writes ? (unsigned long long)native_data_persist_writes : 0ULL,
                     &native_data_persist_syncs ? (unsigned long long)native_data_persist_syncs : 0ULL,
                     &native_data_persist_loaded ? (unsigned long long)native_data_persist_loaded : 0ULL,
                     &native_data_persist_errors ? (unsigned long long)native_data_persist_errors : 0ULL);
        ringStr(u, line);
    }

    if (&native_adreno_metal_diag) {
        const UsbMetalDiag &d = native_adreno_metal_diag;
        usb_snprintf(line, sizeof(line),
                     "[%s t=%us] AGX(prd=%u nrd=%u(%s) op=%u gr=%u cl=%u mcf=%x res=%x mk=%u)\r\n",
                     tag, up, d.property_reads, d.name_reads,
                     d.name_reader[0] ? d.name_reader : "-",
                     d.opens, d.grants, d.calls, d.chk_macf, d.chk_res, d.marks_total);
        ringStr(u, line);
        if (d.report[0]) {
            usb_snprintf(line, sizeof(line), "[%s] R1: %.63s\r\n", tag, d.report);
            ringStr(u, line);
        }
        if (d.report2[0]) {
            usb_snprintf(line, sizeof(line), "[%s] R2: %.63s\r\n", tag, d.report2);
            ringStr(u, line);
        }
    }

    if (peridot_cpufreq_status_text) {
        char cf[192];
        uint32_t cl = peridot_cpufreq_status_text(cf, sizeof(cf));
        if (cl > 0u) {
            usb_snprintf(line, sizeof(line), "[%s] %s\r\n", tag, cf);
            ringStr(u, line);
        }
    }
    if (&native_touch_count) {
        usb_snprintf(line, sizeof(line),
                     "[%s] TOUCH(cnt=%u seq=%u fr=%u v=%u err=%d c=%u lp=%u pe=%u rc=%u p=%u gl=%u hr=%u e=%u/%u/%u)\r\n",
                     tag,
                     native_touch_count,
                     &native_touch_seq ? native_touch_seq : 0u,
                     &native_touch_frames ? native_touch_frames : 0u,
                     &native_touch_valid ? native_touch_valid : 0u,
                     &native_touch_error ? native_touch_error : 0,
                     &native_touch_diag ? native_touch_diag[0] : 0u,
                     &native_touch_diag ? native_touch_diag[1] : 0u,
                     &native_touch_diag ? native_touch_diag[2] : 0u,
                     &native_touch_diag ? native_touch_diag[3] : 0u,
                     &native_touch_diag ? native_touch_diag[4] : 0u,
                     &native_touch_diag ? native_touch_diag[12] : 0u,
                     &native_touch_hid_reports ? native_touch_hid_reports : 0u,
                     &native_touch_edge_install ? native_touch_edge_install[0] : 0u,
                     &native_touch_edge_stats ? native_touch_edge_stats[1] : 0u,
                     &native_touch_edge_stats ? native_touch_edge_stats[2] : 0u);
        ringStr(u, line);
    }
    if (peridot_board_clock_status_text) {
        char ck[224];
        uint32_t kl = peridot_board_clock_status_text(ck, sizeof(ck));
        if (kl > 0u) {
            usb_snprintf(line, sizeof(line), "[%s] %s\r\n", tag, ck);
            ringStr(u, line);
        }
    }
    if (&peridot_icon_sw_injected) {
        usb_snprintf(line, sizeof(line), "[%s] ICCACHE: dirs=%u files=%u isdata=%u unlinked=%u sw_env=%u\r\n",
                     tag,
                     &peridot_iccache_dirs ? (unsigned)peridot_iccache_dirs : 0u,
                     &peridot_iccache_files ? (unsigned)peridot_iccache_files : 0u,
                     &peridot_iccache_isdata ? (unsigned)peridot_iccache_isdata : 0u,
                     &peridot_iccache_unlinked ? (unsigned)peridot_iccache_unlinked : 0u,
                     (unsigned)peridot_icon_sw_injected);
        ringStr(u, line);
    }
    if (peridot_bt_status_text) {
        char bts[256];
        uint32_t bl = peridot_bt_status_text(bts, sizeof(bts));
        if (bl > 0u) {
            ringStr(u, "["); ringStr(u, tag); ringStr(u, "] ");
            ringPush(u, bts, bl);
            ringStr(u, "\r\n");
        }
    }
    if (peridot_sensor_status_text) {
        char snss[320];
        uint32_t sl = peridot_sensor_status_text(snss, sizeof(snss));
        if (sl > 0u) {
            ringStr(u, "["); ringStr(u, tag); ringStr(u, "] ");
            ringPush(u, snss, sl);
            ringStr(u, "\r\n");
        }
    }
    if (tag && tag[0] == 'C' && &native_hid_als_ok) {
        char aps[352];
        usb_snprintf(aps, sizeof(aps),
                     "ALS_PRX-f528: als=%u(ev=%u,op=%u,rep=%u/%u,hr=0x%x,lux=%u,raw=%u/%u,apl=%u) "
                     "prx=%u(ev=%u,op=%u,md=%u,sp=%u,rep=%u/%u,hr=0x%x,near=%u,rsn=0x%x) "
                     "palm=%u(cmd=%u,cnt=%u) dbv=%d/%d off=%u\r\n",
                     native_hid_als_ok,
                     (&native_hid_als_evdrv ? native_hid_als_evdrv : 0u),
                     (&native_hid_als_open ? native_hid_als_open : 0u),
                     (&native_hid_als_reports ? native_hid_als_reports : 0u),
                     (&native_hid_als_ev_dispatched ? native_hid_als_ev_dispatched : 0u),
                     (unsigned)(&native_hid_last_alshr ? native_hid_last_alshr : 0),
                     (&native_hid_cur_lux ? native_hid_cur_lux : 0u),
                     (&native_hid_als_ch0 ? native_hid_als_ch0 : 0u),
                     (&native_hid_als_ch1 ? native_hid_als_ch1 : 0u),
                     (&native_sns_als_apl ? native_sns_als_apl : 1000u),
                     (&native_hid_prx_ok ? native_hid_prx_ok : 0u),
                     (&native_hid_prx_evdrv ? native_hid_prx_evdrv : 0u),
                     (&native_hid_prx_open ? native_hid_prx_open : 0u),
                     (&native_hid_prx_mode ? native_hid_prx_mode : 0u),
                     (&native_hid_prx_sp_cnt ? native_hid_prx_sp_cnt : 0u),
                     (&native_hid_prx_reports ? native_hid_prx_reports : 0u),
                     (&native_hid_prx_ev_dispatched ? native_hid_prx_ev_dispatched : 0u),
                     (unsigned)(&native_hid_last_prxhr ? native_hid_last_prxhr : 0),
                     (&native_hid_cur_prox ? native_hid_cur_prox : 0u),
                     (&native_hid_prx_reason ? native_hid_prx_reason : 0u),
                     (&native_touch_palm ? native_touch_palm : 0u),
                     (&native_touch_palm_cmd_ok ? native_touch_palm_cmd_ok : 0u),
                     (&native_touch_palm_cnt ? native_touch_palm_cnt : 0u),
                     (&native_backlight_stats ? native_backlight_stats[3] : -1),
                     (&native_backlight_stats ? native_backlight_stats[4] : -1),
                     (&peridot_display_off ? peridot_display_off : 0u));
        ringStr(u, aps);
    }
    if (tag && (tag[0] == 'C' || tag[0] == 'I')) {
        emitProbe16kSummary(u, tag);
    }
    if (peridot_iris_status_text) {
        char irs[320];
        uint32_t il = peridot_iris_status_text(irs, sizeof(irs));
        if (il > 0u) {
            ringStr(u, "["); ringStr(u, tag); ringStr(u, "] ");
            ringPush(u, irs, il);
            ringStr(u, "\r\n");
        }
    }
    if (peridot_mpss_status_text) {
        char mps[768]; // F459: keep en1 TX/RX in long-running MPSS snapshots.
        uint32_t ml = peridot_mpss_status_text(mps, sizeof(mps));
        if (ml > 0u) {
            ringStr(u, "["); ringStr(u, tag); ringStr(u, "] ");
            ringPush(u, mps, ml);
            ringStr(u, "\r\n");
        }
    }
}

static bool containsStr(const char *hay, uint32_t hlen, const char *needle) {
    uint32_t nlen = static_cast<uint32_t>(strlen(needle));
    if (nlen == 0u || hlen < nlen) return false;
    for (uint32_t i = 0; i + nlen <= hlen; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

static void earlyPush(UsbConsoleState *u, const char *s, uint32_t n) {
    if (!n || u->earlyLen >= UsbConsoleState::kEarlySize) return;
    uint32_t avail = UsbConsoleState::kEarlySize - u->earlyLen;
    if (n > avail) n = avail;
    memcpy(u->earlyLog + u->earlyLen, s, n);
    u->earlyLen += n;
}

static void flushLineToConsole(UsbConsoleState *u, bool toEarly, bool toRing) {
    uint32_t len = u->lineLen;
    u->lineLen = 0;
    if (!len) return;

    if (containsStr(u->lineBuf, len, "ENOSPC:")) {
        uint32_t nowS = uptimeSec(u);
        if (u->lastEnospcSec != 0u && nowS < u->lastEnospcSec + 5u) {
            u->enospcSuppressed++;
            return;
        }
        if (u->enospcSuppressed > 0u) {
            char note[96];
            int nl = usb_snprintf(note, sizeof(note),
                                  "[USB-FILTER t=%us] suppressed %u repeated ENOSPC lines\r\n",
                                  nowS, u->enospcSuppressed);
            if (nl > 0) {
                if (toEarly) earlyPush(u, note, static_cast<uint32_t>(nl));
                if (toRing)  ringPush(u, note, static_cast<size_t>(nl));
            }
            u->enospcSuppressed = 0u;
        }
        u->lastEnospcSec = nowS ? nowS : 1u;
    }

    if (toEarly) {
        earlyPush(u, u->lineBuf, len);
        earlyPush(u, "\r\n", 2u);
    }
    if (toRing) {
        ringPush(u, u->lineBuf, len);
        ringPush(u, "\r\n", 2u);
    }
}

static void feedMsgChar(UsbConsoleState *u, char c, bool toEarly, bool toRing) {
    if (c == 0 || c == '\r') return;
    if (c == '\n') {
        flushLineToConsole(u, toEarly, toRing);
        return;
    }
    if (u->lineLen < sizeof(u->lineBuf) - 1u) {
        u->lineBuf[u->lineLen++] = c;
    } else {
        flushLineToConsole(u, toEarly, toRing);
        u->lineBuf[u->lineLen++] = c;
    }
}

static void drainMsgBuf(UsbConsoleState *u, bool replayAll, bool toEarly = true, bool toRing = true) {
    if (!&msgbufp || !msgbufp) return;
    const UsbMsgBuf *mb = msgbufp;
    if (!mb->msg_bufc || mb->msg_size <= 0 || mb->msg_size > (2 << 20)) return;
    int sz = mb->msg_size;
    int wx = mb->msg_bufx;
    if (wx < 0 || wx >= sz) return;

    if (replayAll || u->msgLastIdx < 0) {
        /* Dump existing ring content from oldest non-zero byte up to wx */
        int start = 0;
        if (mb->msg_bufc[wx] != 0) {
            /* wrapped: oldest is at wx */
            start = wx;
        }
        int cur = start;
        int emitted = 0;
        if (replayAll) {
            /* Raw replay into TX ring (still filters ENOSPC floods) */
            u->lineLen = 0;
            do {
                feedMsgChar(u, mb->msg_bufc[cur], false, true);
                cur = (cur + 1) % sz;
                if (++emitted >= sz) break;
            } while (cur != wx);
            flushLineToConsole(u, false, true);
        } else {
            do {
                feedMsgChar(u, mb->msg_bufc[cur], toEarly, toRing);
                cur = (cur + 1) % sz;
                if (++emitted >= sz) break;
            } while (cur != wx);
            flushLineToConsole(u, toEarly, toRing);
            u->msgLastIdx = wx;
        }
        return;
    }

    int cur = u->msgLastIdx;
    if (cur == wx) return;
    int guard = 0;
    while (cur != wx && guard < sz) {
        feedMsgChar(u, mb->msg_bufc[cur], toEarly, toRing);
        cur = (cur + 1) % sz;
        ++guard;
    }
    u->msgLastIdx = cur;
}


/* PERIDOT_USB_STAGE2 helpers */
static uint32_t usbCrc32(const void *data, size_t n) {
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (unsigned j = 0; j < 8u; ++j) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static bool parseUintToken(const char **cur, uint32_t maxVal, uint32_t *out) {
    const char *p = *cur;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return false;
    uint32_t v = 0;
    while (*p >= '0' && *p <= '9') {
        uint32_t d = (uint32_t)(*p++ - '0');
        if (v > (maxVal - d) / 10u) return false;
        v = v * 10u + d;
    }
    if (*p && *p != ' ') return false;
    *cur = p;
    *out = v;
    return true;
}

static bool parsePathToken(const char **cur, char *out, size_t cap) {
    const char *p = *cur;
    while (*p == ' ') p++;
    if (*p != '/') return false;
    size_t n = 0;
    while (*p && *p != ' ') {
        if (n + 1 >= cap) return false;
        out[n++] = *p++;
    }
    out[n] = '\0';
    *cur = p;
    return n > 1;
}

static int b64Val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool decodeB64(const char *s, uint8_t *out, size_t cap, size_t *outLen) {
    size_t n = 0;
    while (*s == ' ') s++;
    while (*s && *s != ' ') {
        int a = b64Val(s[0]);
        int b = s[1] ? b64Val(s[1]) : -1;
        if (a < 0 || b < 0 || !s[1] || !s[2] || !s[3]) return false;
        int c = (s[2] == '=') ? -2 : b64Val(s[2]);
        int d = (s[3] == '=') ? -2 : b64Val(s[3]);
        if (c == -1 || d == -1) return false;
        if (n >= cap) return false;
        out[n++] = (uint8_t)((a << 2) | (b >> 4));
        if (c >= 0) {
            if (n >= cap) return false;
            out[n++] = (uint8_t)(((b & 0xf) << 4) | (c >> 2));
            if (d >= 0) {
                if (n >= cap) return false;
                out[n++] = (uint8_t)(((c & 0x3) << 6) | d);
            }
        }
        s += 4;
        if (c == -2 || d == -2) break;
    }
    *outLen = n;
    return true;
}

static uint32_t buildGscControl(uint8_t *out, uint32_t id) {
    static const uint8_t kMagic[8] = { 0, 'G', 'S', 'C', '1', 13, 10, 26 };
    bzero(out, 44u);
    memcpy(out, kMagic, 8u);
    putLe32(out + 8, id ? id : 1u);
    putLe32(out + 12, 2u);
    putLe32(out + 40, usbCrc32(out + 8, 32u));
    return 44u;
}

static uint32_t buildGscPacket(UsbConsoleState *u, uint8_t *out, uint32_t cap) {
    static const uint8_t kMagic[8] = { 0, 'G', 'S', 'C', '1', 13, 10, 26 };
    uint32_t mps = (u->speed == 4u) ? 512u : 64u;
    if (!u->scrBuf || u->scrOff >= u->scrTotal || cap <= 44u) return 0u;
    uint32_t n = u->scrTotal - u->scrOff;
    if (n > 1024u) n = 1024u;
    if (n > cap - 44u) n = cap - 44u;
    if (((44u + n) % mps) == 0u) n--;
    if (!n) return 0u;
    memcpy(out, kMagic, 8u);
    putLe32(out + 8, u->scrId);
    putLe32(out + 12, u->scrSnap);
    out[16] = (uint8_t)(u->scrW & 0xffu);
    out[17] = (uint8_t)(u->scrW >> 8);
    out[18] = (uint8_t)(u->scrH & 0xffu);
    out[19] = (uint8_t)(u->scrH >> 8);
    putLe32(out + 20, u->scrTotal);
    putLe32(out + 24, u->scrOff);
    putLe32(out + 28, n);
    putLe32(out + 32, usbCrc32(u->scrBuf + u->scrOff, n));
    putLe32(out + 36, u->scrCrc);
    putLe32(out + 40, usbCrc32(out + 8, 32u));
    memcpy(out + 44, u->scrBuf + u->scrOff, n);
    u->scrOff += n;
    return 44u + n;
}

static uint32_t buildPflPacket(UsbConsoleState *u, uint8_t *out, uint32_t cap) {
    static const uint8_t kMagic[8] = { 0, 'P', 'F', 'L', '1', 13, 10, 26 };
    uint32_t mps = (u->speed == 4u) ? 512u : 64u;
    if (cap < 36u) return 0u;
    if (u->pflTotal == 0u) {
        memcpy(out, kMagic, 8u);
        putLe32(out + 8, u->pflId);
        putLe32(out + 12, u->pflFlags);
        putLe32(out + 16, 0u);
        putLe32(out + 20, 0u);
        putLe32(out + 24, 0u);
        putLe32(out + 28, 0u);
        putLe32(out + 32, usbCrc32(out + 8, 24u));
        u->pflActive = false;
        return 36u;
    }
    if (!u->pflBuf || u->pflOff >= u->pflTotal || cap <= 36u) return 0u;
    uint32_t n = u->pflTotal - u->pflOff;
    if (n > 1024u) n = 1024u;
    if (n > cap - 36u) n = cap - 36u;
    if (((36u + n) % mps) == 0u) n--;
    if (!n) return 0u;
    memcpy(out, kMagic, 8u);
    putLe32(out + 8, u->pflId);
    putLe32(out + 12, u->pflFlags);
    putLe32(out + 16, u->pflTotal);
    putLe32(out + 20, u->pflOff);
    putLe32(out + 24, n);
    putLe32(out + 28, usbCrc32(u->pflBuf + u->pflOff, n));
    putLe32(out + 32, usbCrc32(out + 8, 24u));
    memcpy(out + 36, u->pflBuf + u->pflOff, n);
    u->pflOff += n;
    if (u->pflOff >= u->pflTotal) u->pflActive = false;
    return 36u + n;
}

static void usbFlushFlow(UsbConsoleState *u);
static void snapStepLog(UsbConsoleState *u, const char *msg) {
    if (!u || !msg) return;
    ringStr(u, msg);
    usbFlushFlow(u);
    IOSleep(5);
}

static bool captureScreenRgb565(UsbConsoleState *u) {
    bool doDirect = !u->scrNoDirectSnap;
    u->scrNoDirectSnap = false;
    snapStepLog(u, "\r\n[SNAP] 1:check-gop\r\n");
    uint64_t gopVa = 0;
    uint32_t rdy = (&native_gop_ready) ? __atomic_load_n(&native_gop_ready, __ATOMIC_ACQUIRE) : 0u;
    if (rdy && &native_gop_virtual && native_gop_virtual) gopVa = native_gop_virtual;
    else if (&native_gop_virtual && native_gop_virtual) gopVa = native_gop_virtual;
    else if (&native_legacy_gop_virtual && native_legacy_gop_virtual) gopVa = native_legacy_gop_virtual;
    PE_Video video = {};
    int pcr = PE_current_console(&video);
    if (!gopVa || pcr != 0 || video.v_depth != 32 ||
        video.v_width < 2 || video.v_height < 2 ||
        video.v_width > 16384 || video.v_height > 16384 ||
        video.v_rowBytes < (uint64_t)video.v_width * 4u) {
        char m[160];
        usb_snprintf(m, sizeof(m), "\r\n[SNAP] err=no-gop rdy=%u pcr=%d va=%llx d=%lu %lux%lu rb=%lu\r\n",
                     rdy, pcr, (unsigned long long)gopVa, (unsigned long)video.v_depth,
                     (unsigned long)video.v_width, (unsigned long)video.v_height,
                     (unsigned long)video.v_rowBytes);
        snapStepLog(u, m);
        return false;
    }
    if (!u->scrBuf) {
        char am[96];
        usb_snprintf(am, sizeof(am), "\r\n[SNAP] 2:alloc %uB\r\n", (unsigned)UsbConsoleState::kScrMaxBytes);
        snapStepLog(u, am);
        u->scrBuf = static_cast<uint8_t *>(IOMallocAligned(UsbConsoleState::kScrMaxBytes, PAGE_SIZE));
        if (!u->scrBuf) {
            snapStepLog(u, "\r\n[SNAP] err=nomem\r\n");
            return false;
        }
        snapStepLog(u, "\r\n[SNAP] 2b:alloc-ok\r\n");
    }
    if (doDirect && &native_legacy_capture_rgb565) {
        uint32_t outHReq = u->scrMaxH ? u->scrMaxH : 678u;
        uint32_t dw = 0, dh = 0, diag[8] = {};
        snapStepLog(u, "\r\n[SNAP] 3:cap565-enter\r\n");
        int crc_rc = native_legacy_capture_rgb565(u->scrBuf, UsbConsoleState::kScrMaxBytes, outHReq, &dw, &dh, diag);
        char dm2[192];
        usb_snprintf(dm2, sizeof(dm2),
                     "\r\n[SNAP] 3b:cap565 rc=%d %ux%u step=%u on=%u boot=%u slot=%d ml=%u str=%u lm=0x%x ub=%u fmt=0x%x\r\n",
                     crc_rc, dw, dh, (&native_legacy_snap_step ? native_legacy_snap_step : 0u),
                     diag[0], diag[1], (int)diag[2], diag[3], diag[4], diag[5], diag[6], diag[7]);
        snapStepLog(u, dm2);
        if (crc_rc == 0 && dw > 0u && dh > 0u) {
            uint32_t total = dw * dh * 2u;
            u->scrId++; if (!u->scrId) u->scrId = 1u;
            u->scrW = dw; u->scrH = dh; u->scrTotal = total; u->scrOff = 0u;
            u->scrCrc = usbCrc32(u->scrBuf, total);
            char rm[96];
            usb_snprintf(rm, sizeof(rm), "\r\n[SNAP] 5:ready id=%u crc=%08x\r\n", u->scrId, u->scrCrc);
            snapStepLog(u, rm);
            return true;
        }
        return false;
    }
    uint32_t outH = u->scrMaxH ? u->scrMaxH : 678u;
    if (outH < 160u) outH = 160u;
    if (outH > UsbConsoleState::kScrMaxH) outH = UsbConsoleState::kScrMaxH;
    uint32_t outW = (uint32_t)((uint64_t)video.v_width * outH / video.v_height);
    if (outW == 0u || outW > UsbConsoleState::kScrMaxW) {
        outW = UsbConsoleState::kScrMaxW;
    }
    uint32_t total = outW * outH * 2u;
    if (total > UsbConsoleState::kScrMaxBytes) return false;
    char cm[128];
    usb_snprintf(cm, sizeof(cm), "\r\n[SNAP] 4:copy %ux%u (%uB) va=%llx rb=%lu\r\n",
                 outW, outH, total, (unsigned long long)gopVa, (unsigned long)video.v_rowBytes);
    snapStepLog(u, cm);
    const volatile uint8_t *base = reinterpret_cast<const volatile uint8_t *>(static_cast<uintptr_t>(gopVa));
    for (uint32_t y = 0; y < outH; ++y) {
        uint32_t sy = (uint32_t)((uint64_t)y * video.v_height / outH);
        const volatile uint32_t *row = reinterpret_cast<const volatile uint32_t *>(base + (size_t)sy * video.v_rowBytes);
        uint8_t *dst = u->scrBuf + (size_t)y * outW * 2u;
        for (uint32_t x = 0; x < outW; ++x) {
            uint32_t sx = (uint32_t)((uint64_t)x * video.v_width / outW);
            uint32_t bgra = row[sx];
            uint16_t px = (uint16_t)((((bgra >> 19) & 31u) << 11) |
                                     (((bgra >> 10) & 63u) << 5) |
                                     ((bgra >> 3) & 31u));
            dst[x * 2u] = (uint8_t)(px & 0xffu);
            dst[x * 2u + 1u] = (uint8_t)(px >> 8);
        }
    }
    u->scrId++;
    if (!u->scrId) u->scrId = 1u;
    u->scrW = outW;
    u->scrH = outH;
    u->scrTotal = total;
    u->scrOff = 0u;
    u->scrCrc = usbCrc32(u->scrBuf, total);
    char dm[96];
    usb_snprintf(dm, sizeof(dm), "\r\n[SNAP] 5:ready id=%u crc=%08x\r\n", u->scrId, u->scrCrc);
    snapStepLog(u, dm);
    return true;
}

static void releaseRemoteInput(UsbConsoleState *u) {
    if (&peridot_remote_touch) (void)peridot_remote_touch(0, 0, 0);
    if (u->btnMask != 0u) {
        u->btnMask = 0u;
        u->btnDeadlineMs = 0ULL;
        if (&peridot_remote_button) (void)peridot_remote_button(0u);
    }
}

static void stage2Tick(UsbConsoleState *u) {
    if (!u || u->mode < 3u) return;
    if (u->btnMask != 0u && uptimeMs(u) >= u->btnDeadlineMs) {
        u->btnMask = 0u;
        u->btnDeadlineMs = 0ULL;
        if (&peridot_remote_button) (void)peridot_remote_button(0u);
    }
}

static void stage2Disconnect(UsbConsoleState *u) {
    if (!u || u->mode < 3u) return;
    releaseRemoteInput(u);
    u->scrLive = false;
    u->scrReq = false;
    u->scrActive = false;
    u->scrCtrlPending = false;
    u->pflActive = false;
    u->binPktLen = 0u;
    u->binYieldLog = false;
}

static bool stage2QueueBinaryPacket(UsbConsoleState *u) {
    if (!u || u->mode < 3u || u->ep2InBusy || !u->configured || !u->dtr) return false;
    if (u->binYieldLog && u->rHead != u->rTail) {
        u->binYieldLog = false;
        return false;
    }
    uint32_t pktLen = 0u;
    if (u->scrCtrlPending) {
        pktLen = buildGscControl(u->binPkt, u->scrId);
        u->scrCtrlPending = false;
    } else if (u->pflActive) {
        pktLen = buildPflPacket(u, u->binPkt, sizeof(u->binPkt));
    } else {
        if (!u->scrActive) {
            uint64_t nowMs = uptimeMs(u);
            if ((!u->scrReq && !u->scrLive) || nowMs < u->scrNextMs) return false;
            u->scrNextMs = nowMs + (1000u / (u->scrMaxFps ? u->scrMaxFps : 1u));
            u->scrSnap = u->scrReq ? 1u : 0u;
            u->scrReq = false;
            if (!captureScreenRgb565(u)) return false;
            u->scrActive = true;
        }
        pktLen = buildGscPacket(u, u->binPkt, sizeof(u->binPkt));
        if (pktLen == 0u || u->scrOff >= u->scrTotal) u->scrActive = false;
    }
    if (!pktLen) return false;
    memcpy(u->dmaVirt + kBulkTxOff, u->binPkt, pktLen);
    cacheClean(u->dmaVirt + kBulkTxOff, pktLen);
    if (dwcStartTrb(u, kEp2In, kTrbEp2In, u->dmaPhys + kBulkTxOff, pktLen, kTrbNormal, &u->ep2InRsc)) {
        u->ep2InBusy = true;
        u->ep2InStartMs = uptimeMs(u);
        u->txBytes += pktLen;
        u->txPackets++;
        u->binYieldLog = true;
        return true;
    }
    return false;
}

static void handleStage2Command(UsbConsoleState *u, const char *cmd) {
    if (!u || !cmd || !cmd[0]) return;
    if (u->mode < 3u) {
        ringStr(u, "\r\n[PUSB] stage2 requires peridot-usb=3\r\n");
        return;
    }
    char out[256];
    if (!strcmp(cmd, "ping") || !strcmp(cmd, "status")) {
        uint32_t tr = (&peridot_remote_touch_ready) ? peridot_remote_touch_ready() : 0u;
        uint32_t br = (&peridot_remote_button_ready) ? peridot_remote_button_ready() : 0u;
        usb_snprintf(out, sizeof(out),
                     "\r\n[PUSB] ok mode=%u spd=%u scr=%ux%u fps=%u live=%u touch_rdy=%u btn_rdy=%u lease_ms=3000\r\n",
                     u->mode, u->speed,
                     (uint32_t)((uint64_t)1220u * u->scrMaxH / 2712u), u->scrMaxH,
                     u->scrMaxFps, u->scrLive ? 1u : 0u, tr, br);
        ringStr(u, out);
    } else if (!strcmp(cmd, "screen.info")) {
        uint32_t diag[8] = {};
        if (&native_legacy_snap_info) native_legacy_snap_info(diag);
        usb_snprintf(out, sizeof(out),
                     "\r\n[PUSB] SINFO step=%u on=%u boot=%u slot=%d ml=%u str=%u lm=0x%x ub=%u fmt=0x%x "
                     "acc=%u rej=%u rsn=%u tmo=%llu eret=%llu ef=%llu d=%u/%u/%u/%u/%u\r\n",
                     (&native_legacy_snap_step ? native_legacy_snap_step : 0u),
                     diag[0], diag[1], (int)diag[2], diag[3], diag[4], diag[5], diag[6], diag[7],
                     &native_legacy_swap_accepted_count ? native_legacy_swap_accepted_count : 0u,
                     &native_legacy_swap_rejected_count ? native_legacy_swap_rejected_count : 0u,
                     &native_legacy_rej_reason ? native_legacy_rej_reason : 0u,
                     &native_legacy_swap_timeouts ? (unsigned long long)native_legacy_swap_timeouts : 0ULL,
                     &native_legacy_early_retires ? (unsigned long long)native_legacy_early_retires : 0ULL,
                     &native_legacy_early_failures ? (unsigned long long)native_legacy_early_failures : 0ULL,
                     &native_legacy_direct ? native_legacy_direct[0] : 0u,
                     &native_legacy_direct ? native_legacy_direct[1] : 0u,
                     &native_legacy_direct ? native_legacy_direct[2] : 0u,
                     &native_legacy_direct ? native_legacy_direct[3] : 0u,
                     &native_legacy_direct ? native_legacy_direct[4] : 0u);
        ringStr(u, out);
    } else if (!strcmp(cmd, "screen.probe")) {
        PE_Video v = {};
        int pcr = PE_current_console(&v);
        usb_snprintf(out, sizeof(out),
                     "\r\n[PUSB] PROBE rdy=%u gop=%llx lgop=%llx lpa=%llx lsz=%llu %ux%u pcr=%d %lux%lu d=%lu rb=%lu pa=%llx\r\n",
                     (&native_gop_ready) ? native_gop_ready : 0u,
                     (&native_gop_virtual) ? (unsigned long long)native_gop_virtual : 0ULL,
                     (&native_legacy_gop_virtual) ? (unsigned long long)native_legacy_gop_virtual : 0ULL,
                     (&native_legacy_gop_physical) ? (unsigned long long)native_legacy_gop_physical : 0ULL,
                     (&native_legacy_gop_bytes) ? (unsigned long long)native_legacy_gop_bytes : 0ULL,
                     (&native_legacy_gop_width) ? native_legacy_gop_width : 0u,
                     (&native_legacy_gop_height) ? native_legacy_gop_height : 0u,
                     pcr, (unsigned long)v.v_width, (unsigned long)v.v_height,
                     (unsigned long)v.v_depth, (unsigned long)v.v_rowBytes,
                     (unsigned long long)v.v_baseAddr);
        ringStr(u, out);
    } else if (!strcmp(cmd, "screen.raw")) {
        u->scrNoDirectSnap = true;
        u->scrReq = true;
        u->scrNextMs = 0ULL;
        ringStr(u, "\r\n[PUSB] screen.raw queued\r\n");
    } else if (!strcmp(cmd, "wifi.scan")) {
        int rc = (&peridot_wifi_scan_now) ? peridot_wifi_scan_now() : -99;
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] wifi.scan rc=%d\r\n", rc);
        ringStr(u, out);
    } else if (!strcmp(cmd, "wifi.stat")) {
        char stbuf[192] = "-";
        if (&peridot_wifi_stat_line) peridot_wifi_stat_line(stbuf, sizeof(stbuf));
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] WIFI: %s\r\n", stbuf);
        ringStr(u, out);
    } else if (!strncmp(cmd, "wifi.join ", 10)) {
        char ssid[36] = {}, pass[68] = {};
        const char *q = cmd + 10;
        while (*q == ' ') ++q;
        size_t si = 0;
        while (*q && *q != ' ' && si + 1 < sizeof(ssid)) ssid[si++] = *q++;
        while (*q == ' ') ++q;
        size_t pi = 0;
        while (*q && *q != ' ' && pi + 1 < sizeof(pass)) pass[pi++] = *q++;
        int rc = (&peridot_wifi_join_ssid) ? peridot_wifi_join_ssid(ssid, pi ? pass : nullptr) : -99;
        char stbuf[160] = "-";
        if (&peridot_wifi_stat_line) peridot_wifi_stat_line(stbuf, sizeof(stbuf));
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] wifi.join ssid=%s plen=%u rc=%d %s\r\n",
                     ssid, (unsigned)pi, rc, stbuf);
        ringStr(u, out);
    } else if (!strcmp(cmd, "screen.snap")) {
        u->scrNoDirectSnap = false;
        u->scrReq = true;
        u->scrNextMs = 0ULL;
        ringStr(u, "\r\n[PUSB] screen.snap queued\r\n");
    } else if (!strcmp(cmd, "screen.start")) {
        u->scrLive = true;
        u->scrNextMs = 0ULL;
        ringStr(u, "\r\n[PUSB] screen.start ok\r\n");
    } else if (!strcmp(cmd, "screen.stop")) {
        u->scrLive = false;
        u->scrReq = false;
        u->scrActive = false;
        u->scrCtrlPending = true;
        ringStr(u, "\r\n[PUSB] screen.stop ok\r\n");
    } else if (!strncmp(cmd, "screen.cfg ", 11)) {
        const char *p = cmd + 11;
        uint32_t h = 0, fps = 0;
        if (!parseUintToken(&p, UsbConsoleState::kScrMaxH, &h) || h < 160u ||
            !parseUintToken(&p, 10u, &fps) || fps == 0u) {
            ringStr(u, "\r\n[PUSB] screen.cfg err=invalid\r\n");
            return;
        }
        u->scrMaxH = h;
        u->scrMaxFps = fps;
        u->scrNextMs = 0ULL;
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] screen.cfg h=%u fps=%u\r\n", h, fps);
        ringStr(u, out);
    } else if (!strcmp(cmd, "touch release") || !strcmp(cmd, "touch cancel")) {
        releaseRemoteInput(u);
        ringStr(u, "\r\n[PUSB] touch released\r\n");
    } else if (!strncmp(cmd, "touch ", 6)) {
        const char *p = cmd + 6;
        int down = 0;
        if (!strncmp(p, "down ", 5)) { down = 1; p += 5; }
        else if (!strncmp(p, "move ", 5)) { down = 1; p += 5; }
        else if (!strncmp(p, "up ", 3)) { down = 0; p += 3; }
        else { ringStr(u, "\r\n[PUSB] touch err=phase\r\n"); return; }
        uint32_t x = 0, y = 0;
        if (!parseUintToken(&p, 65535u, &x) || !parseUintToken(&p, 65535u, &y)) {
            ringStr(u, "\r\n[PUSB] touch err=coords\r\n");
            return;
        }
        if (!&peridot_remote_touch) {
            ringStr(u, "\r\n[PUSB] touch err=unlinked\r\n");
            return;
        }
        (void)peridot_remote_touch(down, (int)x, (int)y);
    } else if (!strncmp(cmd, "btn ", 4)) {
        const char *p = cmd + 4;
        uint32_t bit = 0;
        if (!strncmp(p, "home ", 5)) { bit = 1u; p += 5; }
        else if (!strncmp(p, "power ", 6)) { bit = 2u; p += 6; }
        else if (!strncmp(p, "volup ", 6)) { bit = 4u; p += 6; }
        else if (!strncmp(p, "voldown ", 8)) { bit = 8u; p += 8; }
        else { ringStr(u, "\r\n[PUSB] btn err=key\r\n"); return; }
        uint32_t dn = 0;
        if (!parseUintToken(&p, 1u, &dn)) { ringStr(u, "\r\n[PUSB] btn err=val\r\n"); return; }
        if (!&peridot_remote_button) { ringStr(u, "\r\n[PUSB] btn err=unlinked\r\n"); return; }
        if (dn) { u->btnMask |= bit; u->btnDeadlineMs = uptimeMs(u) + 3000ULL; }
        else { u->btnMask &= ~bit; }
        int ok = peridot_remote_button(u->btnMask);
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] btn mask=0x%x ok=%d\r\n", u->btnMask, ok);
        ringStr(u, out);
    } else if (!strncmp(cmd, "haptic ", 7)) {
        const char *p = cmd + 7;
        uint32_t gain = 0x50u, loops = 0u;
        if (!parseUintToken(&p, 0x80u, &gain) || !parseUintToken(&p, 14u, &loops)) {
            ringStr(u, "\r\n[PUSB] haptic err=args\r\n"); return;
        }
        if (!&peridot_haptics_tap) { ringStr(u, "\r\n[PUSB] haptic err=unlinked\r\n"); return; }
        int hrc = peridot_haptics_tap(gain, loops);
        usb_snprintf(out, sizeof(out), "\r\n[PUSB] haptic gain=%u loops=%u rc=%d st=%d taps=%d err=%d\r\n",
                     gain, loops, hrc,
                     (&native_haptics_stats) ? native_haptics_stats[0] : -99,
                     (&native_haptics_stats) ? native_haptics_stats[2] : 0,
                     (&native_haptics_stats) ? native_haptics_stats[3] : 0);
        ringStr(u, out);
    } else if (!strncmp(cmd, "file.stat ", 10)) {
        const char *p = cmd + 10;
        char path[256];
        if (!parsePathToken(&p, path, sizeof(path))) { ringStr(u, "\r\n[PFL] STAT err=badpath\r\n"); return; }
        vfs_context_t ctx = vfs_context_create(nullptr);
        vnode_t vp = NULLVP;
        int err = ctx ? vnode_open(path, FREAD, 0, 0, &vp, ctx) : ENOMEM;
        off_t sz = 0;
        if (err == 0 && vp) {
            struct vnode_attr va;
            VATTR_INIT(&va);
            VATTR_WANTED(&va, va_data_size);
            if (vnode_getattr(vp, &va, ctx) == 0 && VATTR_IS_SUPPORTED(&va, va_data_size)) {
                sz = (off_t)va.va_data_size;
            }
            vnode_close(vp, FREAD, ctx);
        }
        if (ctx) vfs_context_rele(ctx);
        usb_snprintf(out, sizeof(out), "\r\n[PFL] STAT path=%s size=%lld err=%d\r\n", path, (long long)sz, err);
        ringStr(u, out);
    } else if (!strncmp(cmd, "file.read ", 10)) {
        const char *p = cmd + 10;
        char path[256];
        uint32_t off = 0, len = 0;
        if (!parsePathToken(&p, path, sizeof(path)) ||
            !parseUintToken(&p, 0x7fffffffu, &off) ||
            !parseUintToken(&p, UsbConsoleState::kPflMaxBytes, &len)) {
            ringStr(u, "\r\n[PFL] READ err=args\r\n");
            return;
        }
        if (!u->pflBuf) {
            u->pflBuf = static_cast<uint8_t *>(IOMallocData(UsbConsoleState::kPflMaxBytes));
            if (!u->pflBuf) { ringStr(u, "\r\n[PFL] READ err=nomem\r\n"); return; }
        }
        vfs_context_t ctx = vfs_context_create(nullptr);
        vnode_t vp = NULLVP;
        int err = ctx ? vnode_open(path, FREAD, 0, 0, &vp, ctx) : ENOMEM;
        uint32_t got = 0u;
        if (err == 0 && vp) {
            int resid = 0;
            int rerr = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(u->pflBuf), (int)len, (off_t)off,
                               UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
            err = rerr;
            if (rerr == 0 && resid >= 0 && (uint32_t)resid <= len) got = len - (uint32_t)resid;
            vnode_close(vp, FREAD, ctx);
        }
        if (ctx) vfs_context_rele(ctx);
        u->pflId++;
        if (!u->pflId) u->pflId = 1u;
        u->pflFlags = (err == 0) ? 1u : (0x80000000u | (uint32_t)(err & 0xff));
        u->pflTotal = (err == 0) ? got : 0u;
        u->pflOff = 0u;
        u->pflActive = true;
        usb_snprintf(out, sizeof(out), "\r\n[PFL] READ id=%u path=%s off=%u got=%u err=%d crc=%08x\r\n",
                     u->pflId, path, off, got, err, got ? usbCrc32(u->pflBuf, got) : 0u);
        ringStr(u, out);
    } else if (!strncmp(cmd, "file.write ", 11)) {
        const char *p = cmd + 11;
        char path[256];
        uint32_t off = 0, flags = 0;
        if (!parsePathToken(&p, path, sizeof(path)) ||
            !parseUintToken(&p, 0x7fffffffu, &off) ||
            !parseUintToken(&p, 1u, &flags)) {
            ringStr(u, "\r\n[PFL] WRITE err=args\r\n");
            return;
        }
        uint8_t raw[768];
        uint8_t verify[768];
        size_t rlen = 0;
        if (!decodeB64(p, raw, sizeof(raw), &rlen)) {
            ringStr(u, "\r\n[PFL] WRITE err=badb64\r\n");
            return;
        }
        uint32_t wcrc = usbCrc32(raw, rlen);
        uint32_t vcrc = 0u;
        int err = 0;
        vfs_context_t ctx = vfs_context_create(nullptr);
        vnode_t vp = NULLVP;
        int oflags = O_CREAT | FWRITE | FREAD | (flags ? O_TRUNC : 0);
        err = ctx ? vnode_open(path, oflags, 0644, 0, &vp, ctx) : ENOMEM;
        if (err == 0 && vp) {
            if (flags) (void)vnode_setsize(vp, (off_t)0, 0, ctx);
            int resid = 0;
            err = vn_rdwr(UIO_WRITE, vp, reinterpret_cast<caddr_t>(raw), (int)rlen, (off_t)off,
                          UIO_SYSSPACE, IO_NOAUTH | IO_SYNC, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
            if (err == 0 && rlen > 0) {
                resid = 0;
                err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(verify), (int)rlen, (off_t)off,
                              UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
                if (err == 0 && resid == 0) vcrc = usbCrc32(verify, rlen);
                else if (err == 0) err = EIO;
            }
            vnode_close(vp, FWRITE | FREAD, ctx);
        }
        if (ctx) vfs_context_rele(ctx);
        bool match = (err == 0 && (rlen == 0 || vcrc == wcrc));
        usb_snprintf(out, sizeof(out), "\r\n[PFL] WRITE ok=%u path=%s off=%u len=%lu crc=%08x vcrc=%08x err=%d\r\n",
                     match ? 1u : 0u, path, off, (unsigned long)rlen, wcrc, vcrc, err);
        ringStr(u, out);
    } else if (!strcmp(cmd, "reboot.fastboot")) {
        releaseRemoteInput(u);
        gUsbRebootFastbootReq = 1u;
    } else {
        ringStr(u, "\r\n[PUSB] unknown cmd\r\n");
    }
}

static void handleRxBytes(UsbConsoleState *u, const uint8_t *buf, uint32_t len) {
    u->rxBytes += len;
    u->lastIoSec = uptimeSec(u);
    u->dtr = 1; /* any host RX activates output even if host didn't assert DTR */
    for (uint32_t i = 0; i < len; ++i) {
        uint8_t byte = buf[i];
        if (u->cmdEscState == 1u) {
            if (byte == 'P') { u->cmdEscState = 2u; u->cmdEscLen = 0u; continue; }
            u->cmdEscState = 0u;
        } else if (u->cmdEscState == 2u) {
            if (u->cmdEscLen == 0u && byte == ':') { u->cmdEscState = 3u; continue; }
            u->cmdEscState = 0u;
        } else if (u->cmdEscState == 3u) {
            if (byte == '\n' || byte == '\r') {
                u->cmdEscBuf[u->cmdEscLen] = '\0';
                u->cmdEscState = 0u;
                handleStage2Command(u, u->cmdEscBuf);
            } else if (byte == 0u) {
                u->cmdEscState = 1u; u->cmdEscLen = 0u;
            } else if (u->cmdEscLen + 1u < UsbConsoleState::kCmdEscMax) {
                u->cmdEscBuf[u->cmdEscLen++] = static_cast<char>(byte);
            } else {
                u->cmdEscState = 0u;
            }
            continue;
        } else if (byte == 0u) {
            u->cmdEscState = 1u;
            continue;
        }
        char c = static_cast<char>(byte);
        if (c == 's' || c == 'S') {
            emitStatusSnapshot(u, "CMD");
        } else if (c == 'e' || c == 'E') {
            char hdr[96];
            usb_snprintf(hdr, sizeof(hdr), "\r\n--- EARLY BOOT LOG (%u B latched, suppressed=%u) ---\r\n",
                         u->earlyLen, u->enospcSuppressed);
            ringStr(u, hdr);
            if (u->earlyLen > 0u) ringPush(u, u->earlyLog, u->earlyLen);
            ringStr(u, "--- END EARLY BOOT LOG ---\r\n");
        } else if (c == 'm' || c == 'M') {
            ringStr(u, "\r\n--- REPLAY XNU MSGBUF ---\r\n");
            drainMsgBuf(u, true, false, true);
            ringStr(u, "--- END MSGBUF ---\r\n");
        } else if (c == 'w' || c == 'W') {
            char st[256];
            if (peridot_wpss_status_text) {
                uint32_t sl = peridot_wpss_status_text(st, sizeof(st));
                ringStr(u, "\r\n--- WPSS STATUS ---\r\n");
                if (sl > 0u) ringPush(u, st, sl);
                ringStr(u, "\r\n");
            }
            if (peridot_wpss_get_log) {
                uint32_t wlen = 0;
                const char *wptr = peridot_wpss_get_log(&wlen);
                char hdr[96];
                usb_snprintf(hdr, sizeof(hdr), "--- WPSS LOG (%u B) ---\r\n", wlen);
                ringStr(u, hdr);
                if (wptr && wlen > 0u) ringPush(u, wptr, wlen);
                ringStr(u, "--- END WPSS LOG ---\r\n");
            } else {
                ringStr(u, "\r\n[WPSS] module not linked\r\n");
            }
        } else if (c == 'g' || c == 'G') {
            char ln[224];
            ringStr(u, "\r\n--- GPU / CPU / TOUCH DIAG ---\r\n");
            if (peridot_cpufreq_status_text) {
                char cf[192];
                if (peridot_cpufreq_status_text(cf, sizeof(cf)) > 0u) {
                    usb_snprintf(ln, sizeof(ln), "%s\r\n", cf);
                    ringStr(u, ln);
                }
            }
            if (peridot_power_status_text) {
                char pm[240];
                if (peridot_power_status_text(pm, sizeof(pm)) > 0u) {
                    ringStr(u, pm);
                    ringStr(u, "\r\n");
                }
            }
            if (peridot_thermal_status_text) {
                char th[256];
                if (peridot_thermal_status_text(th, sizeof(th)) > 0u) {
                    ringStr(u, th);
                    ringStr(u, "\r\n");
                }
            }
            if (&native_touch_count) {
                usb_snprintf(ln, sizeof(ln), "TOUCH: cnt=%u seq=%u\r\n",
                             native_touch_count, &native_touch_seq ? native_touch_seq : 0u);
                ringStr(u, ln);
            }
            if (&armcpu_smp_running) {
                usb_snprintf(ln, sizeof(ln),
                             "SMP: run=%u ipi=%llu/%llu tmr=%llu step=%u,%u,%u,%u,%u,%u,%u fail=%u,%u,%u,%u,%u,%u,%u\r\n",
                             armcpu_smp_running,
                             &armcpu_ipi_sent ? (unsigned long long)armcpu_ipi_sent : 0ULL,
                             &armcpu_ipi_interrupts ? (unsigned long long)armcpu_ipi_interrupts : 0ULL,
                             &armcpu_timer_interrupts ? (unsigned long long)armcpu_timer_interrupts : 0ULL,
                             &armcpu_smp_step ? armcpu_smp_step[1] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[2] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[3] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[4] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[5] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[6] : 0u,
                             &armcpu_smp_step ? armcpu_smp_step[7] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[1] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[2] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[3] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[4] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[5] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[6] : 0u,
                             &armcpu_smp_fail ? armcpu_smp_fail[7] : 0u);
                ringStr(u, ln);
            }
            if (&sheng_sigp_recovered) {
                usb_snprintf(ln, sizeof(ln),
                             "SIGP: rec=%u iclr=%u iref=%u idle=%u,%u,%u,%u,%u,%u,%u,%u dis=%u,%u,%u,%u,%u,%u,%u,%u\r\n",
                             sheng_sigp_recovered,
                             &sheng_idle_sigp_cleared ? sheng_idle_sigp_cleared : 0u,
                             &sheng_idle_sigp_refused ? sheng_idle_sigp_refused : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[0] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[1] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[2] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[3] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[4] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[5] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[6] : 0u,
                             &sheng_idle_enter ? sheng_idle_enter[7] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[0] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[1] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[2] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[3] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[4] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[5] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[6] : 0u,
                             &sheng_idle_disallowed ? sheng_idle_disallowed[7] : 0u);
                ringStr(u, ln);
            }
            if (&native_gpu_irq) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_IRQ: st=%u cnt=%u nz=%u last=0x%x emp=%u mask=0x%x rb=0x%x sleep=%u spin=%u tmo=%u pause=%uus grace=%u/%u\r\n",
                             native_gpu_irq[0], native_gpu_irq[1], native_gpu_irq[2],
                             native_gpu_irq[3], native_gpu_irq[4], native_gpu_irq[6], native_gpu_irq[5],
                             &native_gpu_idle_stats ? native_gpu_idle_stats[0] : 0u,
                             &native_gpu_idle_stats ? native_gpu_idle_stats[1] : 0u,
                             &native_gpu_idle_stats ? native_gpu_idle_stats[2] : 0u,
                             &native_gpu_idle_stats ? native_gpu_idle_stats[3] : 0u,
                             &native_gpu_idle_stats ? native_gpu_idle_stats[4] : 0u,
                             &native_gpu_idle_stats ? native_gpu_idle_stats[5] : 0u);
                ringStr(u, ln);
            }
            if (&native_adreno_fence_wait) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_WAIT: outer=%llu tot=%lluus pauses=%llu max=%lluus fence=%u/%u/%u/%u/%u/%u\r\n",
                             &native_adreno_wait_outer ? (unsigned long long)native_adreno_wait_outer[0] : 0ULL,
                             &native_adreno_wait_outer ? (unsigned long long)native_adreno_wait_outer[1] : 0ULL,
                             &native_adreno_wait_outer ? (unsigned long long)native_adreno_wait_outer[2] : 0ULL,
                             &native_adreno_wait_outer ? (unsigned long long)native_adreno_wait_outer[3] : 0ULL,
                             native_adreno_fence_wait[0], native_adreno_fence_wait[1],
                             native_adreno_fence_wait[2], native_adreno_fence_wait[3],
                             native_adreno_fence_wait[4], native_adreno_fence_wait[5]);
                ringStr(u, ln);
            }
            if (&native_legacy_copy_n) {
                uint64_t cn = native_legacy_copy_n;
                /* SM8635 arch timer = 19.2 MHz -> ticks * 10 / 192 = microseconds */
                uint64_t last_us = (native_legacy_copy_last * 10ULL) / 192ULL;
                uint64_t max_us  = (native_legacy_copy_max  * 10ULL) / 192ULL;
                uint64_t avg_us  = cn ? ((native_legacy_copy_sum / cn) * 10ULL) / 192ULL : 0ULL;
                usb_snprintf(ln, sizeof(ln),
                             "DISP_COPY: n=%llu last=%lluus max=%lluus avg=%lluus gw(hold=%u tot=%uus max=%uus giveup=%u slow8ms=%u)\r\n",
                             (unsigned long long)cn,
                             (unsigned long long)last_us,
                             (unsigned long long)max_us,
                             (unsigned long long)avg_us,
                             &native_legacy_direct ? native_legacy_direct[9]  : 0u,
                             &native_legacy_direct ? native_legacy_direct[10] : 0u,
                             &native_legacy_direct ? native_legacy_direct[11] : 0u,
                             &native_legacy_direct ? native_legacy_direct[12] : 0u,
                             &native_legacy_direct ? native_legacy_direct[13] : 0u);
                ringStr(u, ln);
            }
            if (&native_gop_gpu_offers) {
                usb_snprintf(ln, sizeof(ln),
                             "GOP_OFFER: offers=%llu done=%llu fail=%llu aband=%llu reasons=%u/%u/%u/%u\r\n",
                             (unsigned long long)native_gop_gpu_offers,
                             (unsigned long long)native_gop_gpu_completions,
                             (unsigned long long)native_gop_gpu_failures,
                             (unsigned long long)native_gop_gpu_abandoned,
                             &native_gop_wait_reasons ? native_gop_wait_reasons[0] : 0u,
                             &native_gop_wait_reasons ? native_gop_wait_reasons[1] : 0u,
                             &native_gop_wait_reasons ? native_gop_wait_reasons[2] : 0u,
                             &native_gop_wait_reasons ? native_gop_wait_reasons[3] : 0u);
                ringStr(u, ln);
            }
            if (&native_gop_wait_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "GOP_WAIT: calls=%llu tmo=%llu last_ms=%llu last_ns=%llu min_ns=%llu max_ns=%llu sum_ns=%llu\r\n",
                             (unsigned long long)native_gop_wait_stats[0],
                             (unsigned long long)native_gop_wait_stats[1],
                             (unsigned long long)native_gop_wait_stats[2],
                             (unsigned long long)native_gop_wait_stats[3],
                             (unsigned long long)native_gop_wait_stats[4],
                             (unsigned long long)native_gop_wait_stats[5],
                             (unsigned long long)native_gop_wait_stats[6]);
                ringStr(u, ln);
            }
            if (native_legacy_prepare_report) {
                char pr[192];
                if (native_legacy_prepare_report(pr, sizeof(pr)) > 0u) {
                    usb_snprintf(ln, sizeof(ln), "PREPARE: %s\r\n", pr);
                    ringStr(u, ln);
                }
            }
            if (&native_air_cache_stage) {
                int mc_d = -1, mc_f = -1, ng_d = -1, ng_f = -1, tmp_d = -1, tmp_f = -1, bnd_d = -1, bnd_f = -1, fb_d = -1, fb_f = -1;
                if (&native_air_cache_dir_stats) {
                    native_air_cache_dir_stats("/private/var/mobile/Library/Caches/NativeAdrenoMetal.cache/air-v3", &mc_d, &mc_f);
                    native_air_cache_dir_stats("/private/var/ngpu/air-cache", &ng_d, &ng_f);
                    native_air_cache_dir_stats("/private/var/tmp/NativeAdrenoMetal.cache/air-v3", &tmp_d, &tmp_f);
                    native_air_cache_dir_stats("/System/Library/Extensions/NativeAdrenoMetal.bundle/air-cache", &bnd_d, &bnd_f);
                    native_air_cache_dir_stats("/private/var/mobile/Library/Caches/NativeAdrenoMetalV2-air-cache", &fb_d, &fb_f);
                }
                usb_snprintf(ln, sizeof(ln),
                             "AIR_CACHE: stage=%d st=%d pin=%d mac=%llu ng=%d/%d mc=%d/%d tmp=%d/%d bnd=%d/%d fb=%d/%d\r\n",
                             native_air_cache_stage,
                             &native_air_cache_status ? native_air_cache_status : -1,
                             (&native_air_cache_dir_vp && native_air_cache_dir_vp != nullptr) ? 1 : 0,
                             (unsigned long long)(&native_air_cache_mac_allows ? native_air_cache_mac_allows : 0ULL),
                             ng_d, ng_f, mc_d, mc_f, tmp_d, tmp_f, bnd_d, bnd_f, fb_d, fb_f);
                ringStr(u, ln);
            }
            {
                const uint64_t pb = &gPhysBase ? (uint64_t)gPhysBase : 0ULL;
                const uint64_t ps = &gPhysSize ? (uint64_t)gPhysSize : 0ULL;
                const uint64_t mm = (uint64_t)max_mem;
                const uint64_t ma = (uint64_t)max_mem_actual;
                const uint64_t ss = (uint64_t)sane_size;
                const uint32_t ex = &vm_page_excluded_pages ? vm_page_excluded_pages : 0u;
                usb_snprintf(ln, sizeof(ln),
                             "MEM: phys=0x%llx+0x%llx(%lluMiB) max=%lluMiB actual=%lluMiB sane=%lluMiB excl_pg=%u\r\n",
                             (unsigned long long)pb, (unsigned long long)ps, (unsigned long long)(ps >> 20),
                             (unsigned long long)(mm >> 20), (unsigned long long)(ma >> 20),
                             (unsigned long long)(ss >> 20), ex);
                ringStr(u, ln);
            }
            if (&native_legacy_copy_cache) {
                usb_snprintf(ln, sizeof(ln), "DISP_CACHE: hit=%llu miss=%llu\r\n",
                             (unsigned long long)native_legacy_copy_cache[0],
                             (unsigned long long)native_legacy_copy_cache[1]);
                ringStr(u, ln);
            }
            if (&native_legacy_async_copy) {
                usb_snprintf(ln, sizeof(ln),
                             "DISP_ASYNC: disp=%llu done=%llu early=%llu sync=%llu\r\n",
                             (unsigned long long)native_legacy_async_copy[0],
                             (unsigned long long)native_legacy_async_copy[1],
                             (unsigned long long)native_legacy_async_copy[2],
                             (unsigned long long)native_legacy_async_copy[3]);
                ringStr(u, ln);
            }
            if (&native_legacy_dpu_db) {
                uint64_t ok = native_legacy_dpu_db[7];
                uint64_t avg_us = ok ? (native_legacy_dpu_db[9] / ok) : 0ULL;
                usb_snprintf(ln, sizeof(ln),
                             "DPU_DB: st=%llu ver=0x%llx mask=0x%llx ctl=0x%llx pa=0x%llx/0x%llx flips=%llu ok=%llu tmo=%llu avg=%lluus max=%lluus last=%lluus v0=0x%llx/%llu v1=0x%llx/%llu\r\n",
                             (unsigned long long)native_legacy_dpu_db[0],
                             (unsigned long long)native_legacy_dpu_db[1],
                             (unsigned long long)native_legacy_dpu_db[2],
                             (unsigned long long)native_legacy_dpu_db[3],
                             (unsigned long long)native_legacy_dpu_db[4],
                             (unsigned long long)native_legacy_dpu_db[5],
                             (unsigned long long)native_legacy_dpu_db[6],
                             (unsigned long long)ok,
                             (unsigned long long)native_legacy_dpu_db[8],
                             (unsigned long long)avg_us,
                             (unsigned long long)native_legacy_dpu_db[10],
                             (unsigned long long)native_legacy_dpu_db[11],
                             (unsigned long long)native_legacy_dpu_db[12],
                             (unsigned long long)native_legacy_dpu_db[14],
                             (unsigned long long)native_legacy_dpu_db[13],
                             (unsigned long long)native_legacy_dpu_db[15]);
                ringStr(u, ln);
            }
            if (&native_legacy_dfps) {
                usb_snprintf(ln, sizeof(ln),
                             "DISP_DFPS: st=%llu panel=%llu intf=0x%llx vt=%llu->%llu hz=%llu.%llu->%llu.%llu vp=%llu->%llu pf=%llu->%llu hsync=0x%llx act=0x%llx err=0x%llx\r\n",
                             (unsigned long long)native_legacy_dfps[0],
                             (unsigned long long)native_legacy_dfps[1],
                             (unsigned long long)native_legacy_dfps[2],
                             (unsigned long long)(((native_legacy_dfps[3] >> 16) & 0xFFFFull) ? (((native_legacy_dfps[3] >> 16) & 0xFFFFull) + 1ull) : 0ull),
                             (unsigned long long)(((native_legacy_dfps[4] >> 16) & 0xFFFFull) ? (((native_legacy_dfps[4] >> 16) & 0xFFFFull) + 1ull) : 0ull),
                             (unsigned long long)(native_legacy_dfps[12] / 10ull),
                             (unsigned long long)(native_legacy_dfps[12] % 10ull),
                             (unsigned long long)(native_legacy_dfps[13] / 10ull),
                             (unsigned long long)(native_legacy_dfps[13] % 10ull),
                             (unsigned long long)native_legacy_dfps[6],
                             (unsigned long long)native_legacy_dfps[7],
                             (unsigned long long)native_legacy_dfps[8],
                             (unsigned long long)native_legacy_dfps[9],
                             (unsigned long long)native_legacy_dfps[5],
                             (unsigned long long)native_legacy_dfps[14],
                             (unsigned long long)native_legacy_dfps[15]);
                ringStr(u, ln);
            }
            if (&native_gpu_opp_info) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_OPP: opp=%u(%uMHz) bw=%u err=0x%x\r\n",
                             native_gpu_opp_info[0],
                             native_gpu_opp_info[2],
                             native_gpu_opp_info[1],
                             native_gpu_opp_info[3]);
                ringStr(u, ln);
            }
            if (&native_gpu_dcvs) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_DCVS: en=%u cur=%u chg=%u fail=%u busy=%u%% tch=%u wk=%u rsn=%u/%u/%u/%u/%u/%u/%u/%u\r\n",
                             native_gpu_dcvs[0], native_gpu_dcvs[1], native_gpu_dcvs[2],
                             native_gpu_dcvs[3], native_gpu_dcvs[4], native_gpu_dcvs[13],
                             native_gpu_dcvs[14],
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[1] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[2] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[3] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[4] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[5] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[6] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[7] : 0u,
                             &native_gpu_dcvs_reasons ? native_gpu_dcvs_reasons[8] : 0u);
                ringStr(u, ln);
            }
            if (&boot_reset_wdt_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "WDT: st=%d tmo_rc=%d en_rc=%d pings=%d prc=%d wst=%d ws=%d wcpu=0x%x snap_step=%u\r\n",
                             boot_reset_wdt_stats[0], boot_reset_wdt_stats[1],
                             boot_reset_wdt_stats[2], boot_reset_wdt_stats[3],
                             boot_reset_wdt_stats[4], boot_reset_wdt_stats[5],
                             boot_reset_wdt_stats[6], (unsigned)boot_reset_wdt_stats[7],
                             (&native_legacy_snap_step) ? native_legacy_snap_step : 0u);
                ringStr(u, ln);
            }
            if (&peridot_ioa2_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "IOA2: st=%d err=%d spk=%d rcv=%d mic=%d act=%d outk=%d ink=%d wd=%d tap=%d vol=%d pk=%d dsp=%u\r\n",
                             peridot_ioa2_stats[0], peridot_ioa2_stats[1],
                             peridot_ioa2_stats[2], peridot_ioa2_stats[3],
                             peridot_ioa2_stats[4], peridot_ioa2_stats[5],
                             peridot_ioa2_stats[6], peridot_ioa2_stats[7],
                             peridot_ioa2_stats[8], peridot_ioa2_stats[9],
                             peridot_ioa2_stats[10], peridot_ioa2_stats[11],
                             (&native_audio_dsp_stats) ? (unsigned)native_audio_dsp_stats[0] : 0u);
                ringStr(u, ln);
            }
            if (&boot_ui_trace_hot_rows) {
                static char hotRows[8][120];
                unsigned hn = boot_ui_trace_hot_rows(hotRows, 8u);
                for (unsigned hi = 0; hi < hn; ++hi) {
                    usb_snprintf(ln, sizeof(ln), "HOT: %s\r\n", hotRows[hi]);
                    ringStr(u, ln);
                }
            }
            if (&native_cam_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "CAM: st=0x%x cci=0x%x/0x%x geni=0x%x w=%u(0x%x,e=0x%x) u=%u(0x%x,e=0x%x) f=%u(0x%x,e=0x%x) r=0x%x/0x%x gdsc=0x%x/0x%x clk=0x%x/0x%x/0x%x halt=0x%x c68=0x%x err=0x%x\r\n",
                             native_cam_stats[0], native_cam_stats[1], native_cam_stats[2], native_cam_stats[3],
                             native_cam_stats[4], native_cam_stats[5], native_cam_stats[6],
                             native_cam_stats[7], native_cam_stats[8], native_cam_stats[9],
                             native_cam_stats[10], native_cam_stats[11], native_cam_stats[12],
                             native_cam_stats[13], native_cam_stats[14], native_cam_stats[15], native_cam_stats[22],
                             native_cam_stats[16], native_cam_stats[17], native_cam_stats[18],
                             native_cam_stats[19], native_cam_stats[20], native_cam_stats[23]);
                ringStr(u, ln);
            }
            if (&native_haptics_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "HAPT: st=%d id=0x%x taps=%d err=%d last=0x%x fw=0x%x glb=0x%x int=0x%x gain=0x%x irq=%d\r\n",
                             native_haptics_stats[0], (unsigned)native_haptics_stats[1],
                             native_haptics_stats[2], native_haptics_stats[3],
                             (unsigned)native_haptics_stats[4], (unsigned)native_haptics_stats[5],
                             (unsigned)native_haptics_stats[6], (unsigned)native_haptics_stats[7],
                             (unsigned)native_haptics_stats[8], native_haptics_stats[9]);
                ringStr(u, ln);
            }
            if (&native_buttons_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "BTN: st=%d irq=%d rep=%d mask=0x%x apid=%d/%d off=%d pdc=0x%x err=%d spur=%d hid=%u last=0x%x/0x%x/%u\r\n",
                             native_buttons_stats[0], native_buttons_stats[1],
                             native_buttons_stats[2], native_buttons_stats[3],
                             native_buttons_stats[4], native_buttons_stats[5],
                             native_buttons_stats[6], (unsigned)native_buttons_stats[7],
                             native_buttons_stats[8], native_buttons_stats[9],
                             (&peridot_buttons_hid_events) ? peridot_buttons_hid_events : 0u,
                             (&peridot_buttons_hid_trace) ? peridot_buttons_hid_trace[0] : 0u,
                             (&peridot_buttons_hid_trace) ? peridot_buttons_hid_trace[1] : 0u,
                             (&peridot_buttons_hid_trace) ? peridot_buttons_hid_trace[2] : 0u);
                ringStr(u, ln);
            }
            if (&peridot_wifi_stat_line) {
                char stbuf[192] = "-";
                peridot_wifi_stat_line(stbuf, sizeof(stbuf));
                usb_snprintf(ln, sizeof(ln), "WSTAT: %s\r\n", stbuf);
                ringStr(u, ln);
            }
                        if (&peridot_wifi_persist_stats) {
                uint32_t wps[8] = {};
                char wssid[36] = {};
                peridot_wifi_persist_stats(wps, wssid, sizeof(wssid));
                usb_snprintf(ln, sizeof(ln),
                             "WIFI_PERSIST: en=%u saved=%u auto=%u saves=%u att=%u ok=%u ign=%u rc=%u ssid=%s\r\n",
                             wps[0], wps[1], wps[2], wps[3], wps[4], wps[5], wps[6], wps[7],
                             wssid[0] ? wssid : "-");
                ringStr(u, ln);
            }
            if (&native_adsp_stats) {
                const char *atxt = (&native_adsp_text && native_adsp_text[0]) ? native_adsp_text : "-";
                usb_snprintf(ln, sizeof(ln),
                             "ADSP: stg=%d err=%d irq=%d slave=0x%x items=0x%x qmp=0x%x rsc=0x%x fw=%dKB boot=%dms glink(rx=%d tx=%d up=0x%x unk=%d) scm=%d/%d vote=0x%x txt=%s\r\n",
                             native_adsp_stats[0], native_adsp_stats[1], native_adsp_stats[2],
                             (unsigned)native_adsp_stats[3], (unsigned)native_adsp_stats[4],
                             (unsigned)native_adsp_stats[5], (unsigned)native_adsp_stats[6],
                             native_adsp_stats[7], native_adsp_stats[8],
                             native_adsp_stats[9], native_adsp_stats[10],
                             (unsigned)native_adsp_stats[11], native_adsp_stats[12],
                             native_adsp_stats[13], native_adsp_stats[14],
                             (unsigned)native_adsp_stats[15], atxt);
                ringStr(u, ln);
                if (ln[0] && ln[strlen(ln) - 1] != '\n') ringStr(u, "\r\n");
            }
            if (peridot_sensor_status_text) {
                char snss[320];
                uint32_t sl = peridot_sensor_status_text(snss, sizeof(snss));
                if (sl > 0u) {
                    ringPush(u, snss, sl);
                    ringStr(u, "\r\n");
                }
            }
            if (peridot_fastrpc_status_text) {
                char frs[320];
                uint32_t fl = peridot_fastrpc_status_text(frs, sizeof(frs));
                if (fl > 0u) {
                    ringPush(u, frs, fl);
                    ringStr(u, "\r\n");
                }
            }
            if (&native_hid_as_ok) {
                usb_snprintf(ln, sizeof(ln),
                             "HID_SNS-f356: as=%u(ev=%u,op=%u) gs=%u(ev=%u,op=%u) os=%u(ev=%u,op=%u) ori=%u(chg=%u,rep=%u,hr=0x%x,ts=0x%x) arep=%u(hr=0x%x) grep=%u(hr=0x%x) A=(%d,%d,%d)mg G=(%d,%d,%d)mdps\r\n",
                             native_hid_as_ok, native_hid_as_evdrv, native_hid_as_open,
                             native_hid_gs_ok, native_hid_gs_evdrv, native_hid_gs_open,
                             native_hid_os_ok, native_hid_os_evdrv, native_hid_os_open,
                             native_hid_cur_orient, (&native_hid_orient_changes ? native_hid_orient_changes : 0u),
                             native_hid_orient_reports, (unsigned)native_hid_last_ohr,
                             (&native_hid_orient_ts_lo ? native_hid_orient_ts_lo : 0u),
                             native_hid_accel_reports, (unsigned)native_hid_last_ahr,
                             native_hid_gyro_reports, (unsigned)native_hid_last_ghr,
                             native_hid_last_ax, native_hid_last_ay, native_hid_last_az,
                             native_hid_last_gx, native_hid_last_gy, native_hid_last_gz);
                ringStr(u, ln);
                if (peridot_hid_orient_hist_text) {
                    char ohs[256];
                    uint32_t ol = peridot_hid_orient_hist_text(ohs, sizeof(ohs));
                    if (ol > 0u) { ringPush(u, ohs, ol); ringStr(u, "\r\n"); }
                }
                if (&native_hid_als_ok) {
                    char aps[352];
                    usb_snprintf(aps, sizeof(aps),
                                 "ALS_PRX-f528: als=%u(ev=%u,op=%u,rep=%u/%u,hr=0x%x,lux=%u,raw=%u/%u,apl=%u) "
                                 "prx=%u(ev=%u,op=%u,md=%u,sp=%u,rep=%u/%u,hr=0x%x,near=%u,rsn=0x%x) "
                                 "palm=%u(cmd=%u,cnt=%u) dbv=%d/%d off=%u\r\n",
                                 native_hid_als_ok,
                                 (&native_hid_als_evdrv ? native_hid_als_evdrv : 0u),
                                 (&native_hid_als_open ? native_hid_als_open : 0u),
                                 (&native_hid_als_reports ? native_hid_als_reports : 0u),
                                 (&native_hid_als_ev_dispatched ? native_hid_als_ev_dispatched : 0u),
                                 (unsigned)(&native_hid_last_alshr ? native_hid_last_alshr : 0),
                                 (&native_hid_cur_lux ? native_hid_cur_lux : 0u),
                                 (&native_hid_als_ch0 ? native_hid_als_ch0 : 0u),
                                 (&native_hid_als_ch1 ? native_hid_als_ch1 : 0u),
                                 (&native_sns_als_apl ? native_sns_als_apl : 1000u),
                                 (&native_hid_prx_ok ? native_hid_prx_ok : 0u),
                                 (&native_hid_prx_evdrv ? native_hid_prx_evdrv : 0u),
                                 (&native_hid_prx_open ? native_hid_prx_open : 0u),
                                 (&native_hid_prx_mode ? native_hid_prx_mode : 0u),
                                 (&native_hid_prx_sp_cnt ? native_hid_prx_sp_cnt : 0u),
                                 (&native_hid_prx_reports ? native_hid_prx_reports : 0u),
                                 (&native_hid_prx_ev_dispatched ? native_hid_prx_ev_dispatched : 0u),
                                 (unsigned)(&native_hid_last_prxhr ? native_hid_last_prxhr : 0),
                                 (&native_hid_cur_prox ? native_hid_cur_prox : 0u),
                                 (&native_hid_prx_reason ? native_hid_prx_reason : 0u),
                                 (&native_touch_palm ? native_touch_palm : 0u),
                                 (&native_touch_palm_cmd_ok ? native_touch_palm_cmd_ok : 0u),
                                 (&native_touch_palm_cnt ? native_touch_palm_cnt : 0u),
                                 (&native_backlight_stats ? native_backlight_stats[3] : -1),
                                 (&native_backlight_stats ? native_backlight_stats[4] : -1),
                                 (&peridot_display_off ? peridot_display_off : 0u));
                    ringStr(u, aps);
                }
            }
            if (&native_battery_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "BATT: stg=%d pct=%d%% mv=%d ma=%d temp=%d flg=0x%x cyc=%d ans=%d tmo=%u err=%u ntf=%d usb=%d full=%d des=%d cc=%d drop=%u ign=%u ref=%d\r\n",
                             native_battery_stats[0], native_battery_stats[1], native_battery_stats[2],
                             native_battery_stats[3], native_battery_stats[4],
                             (unsigned)native_battery_stats[5], native_battery_stats[6],
                             native_battery_stats[7],
                             (unsigned)(native_battery_stats[8] & 0xffff),
                             (unsigned)((native_battery_stats[8] >> 16) & 0xffff),
                             native_battery_stats[9], native_battery_stats[10],
                             native_battery_stats[11], native_battery_stats[12],
                             native_battery_stats[13],
                             (unsigned)(native_battery_stats[14] & 0xffff),
                             (unsigned)((native_battery_stats[14] >> 16) & 0xffff),
                             native_battery_stats[15]);
                ringStr(u, ln);
            }
            if (&native_charger_stats) {
                uint32_t sc = static_cast<uint32_t>(native_charger_stats[13]);
                unsigned pAtt = (&native_usb_phy_stats) ? (unsigned)native_usb_phy_stats[0] : (u->phyAttached ? 1u : 0u);
                unsigned pDet = (&native_usb_phy_stats) ? (unsigned)native_usb_phy_stats[1] : (unsigned)u->detachCount;
                unsigned pRea = (&native_usb_phy_stats) ? (unsigned)native_usb_phy_stats[2] : (unsigned)u->attachCount;
                usb_snprintf(ln, sizeof(ln),
                             "CHG: vbus=%dmV ibus=%dmA icl=%dmA adap=%d real=%d auth=%d bap=%d pdv=%d fast=%d pmax=%dW apdo=%dW ccl=%d fcc=%dmA set=%u/%u pol=0x%x susp=%d phy=%u(%u/%u)\r\n",
                             native_charger_stats[0], native_charger_stats[1],
                             native_charger_stats[2], native_charger_stats[3],
                             native_charger_stats[4], native_charger_stats[5],
                             native_charger_stats[6], native_charger_stats[7],
                             native_charger_stats[8], native_charger_stats[9],
                             native_charger_stats[10], native_charger_stats[11],
                             native_charger_stats[12],
                             sc & 0xffffu, (sc >> 16) & 0xffffu,
                             (unsigned)native_charger_stats[14],
                             native_charger_stats[15],
                             pAtt, pDet, pRea);
                ringStr(u, ln);
            }
            if (&native_wall_charger_stats && native_wall_charger_stats[0] > 0) {
                uint32_t wf = static_cast<uint32_t>(native_wall_charger_stats[10]);
                usb_snprintf(ln, sizeof(ln),
                             "WALL: vbus=%dmV ibus=%dmA icl=%dmA ma=%dmA adap=%d real=%d xm=%d fast=%d pmax=%dW apdo=%dW flg=0x%x ccl=%d fcc=%dmA temp=%d max=%dmV/%dmA\r\n",
                             native_wall_charger_stats[0], native_wall_charger_stats[1],
                             native_wall_charger_stats[2], native_wall_charger_stats[3],
                             native_wall_charger_stats[4], native_wall_charger_stats[5],
                             native_wall_charger_stats[6], native_wall_charger_stats[7],
                             native_wall_charger_stats[8], native_wall_charger_stats[9],
                             wf, native_wall_charger_stats[11], native_wall_charger_stats[12],
                             native_wall_charger_stats[13], native_wall_charger_stats[14],
                             native_wall_charger_stats[15]);
                ringStr(u, ln);
            }
            if (peridot_battery_vdm_status_text) {
                char vtxt[224];
                if (peridot_battery_vdm_status_text(vtxt, sizeof(vtxt)) > 0u) {
                    ringStr(u, vtxt);
                    ringStr(u, "\r\n");
                }
            }
            if (&native_backlight_stats) {
                char btxt[96];
                btxt[0] = 0;
                if (&native_backlight_text) {
                    for (unsigned bi = 0; bi < sizeof(btxt) - 1; ++bi) {
                        char c = native_backlight_text[bi];
                        if (!c) { btxt[bi] = 0; break; }
                        btxt[bi] = (c >= 32 && c < 127) ? c : '.';
                        btxt[bi + 1] = 0;
                    }
                }
                unsigned vmm_tot = (&peridot_bl_vmm_stats) ? (unsigned)peridot_bl_vmm_stats[0] : 0u;
                unsigned vmm_zero = (&peridot_bl_vmm_stats) ? (unsigned)peridot_bl_vmm_stats[1] : 0u;
                usb_snprintf(ln, sizeof(ln),
                             "BL: stg=%d ver=0x%x ctrl=0x%x cur=%d tgt=%d raw=%d calls=%d ok=%d tmo=%d mode=%u/%u st0=0x%x intr=0x%x trig=0x%x sch=0x%x dma=0x%x en=0x%x vmm=%u/%u [%s]\r\n",
                             native_backlight_stats[0],
                             (unsigned)native_backlight_stats[1], (unsigned)native_backlight_stats[2],
                             native_backlight_stats[3], native_backlight_stats[4],
                             native_backlight_stats[5], native_backlight_stats[6],
                             native_backlight_stats[7], native_backlight_stats[8],
                             (unsigned)(native_backlight_stats[9] & 0xffff),
                             (unsigned)((native_backlight_stats[9] >> 16) & 0xffff),
                             (unsigned)native_backlight_stats[10], (unsigned)native_backlight_stats[11],
                             (unsigned)native_backlight_stats[12], (unsigned)native_backlight_stats[13],
                             (unsigned)native_backlight_stats[14], (unsigned)native_backlight_stats[15],
                             vmm_tot, vmm_zero, btxt);
                ringStr(u, ln);
            }
            if (&native_audio_stats) {
                char atxt[64];
                atxt[0] = 0;
                if (&native_audio_text) {
                    int ai = 0;
                    for (; ai < 63 && native_audio_text[ai]; ++ai) {
                        char c = native_audio_text[ai];
                        atxt[ai] = (c >= 0x20 && c < 0x7f) ? c : '?';
                    }
                    atxt[ai] = 0;
                }
                int hstg = &native_audio_hal_stage ? native_audio_hal_stage : -1;
                int hst  = &native_audio_hal_status ? native_audio_hal_status : -1;
                usb_snprintf(ln, sizeof(ln),
                             "AUDIO: stg=%d hal=%d/%d open=%d/%d run=%d io=%d/%d vol=%d mute=%d ext=%d sel=%u/%u map=%u/%u hclk=%u cyc=%u fk=%d nz=%d pk=%d zts=%d [%s]\r\n",
                             native_audio_stats[0], hstg, hst, native_audio_stats[1], native_audio_stats[2],
                             native_audio_stats[3], native_audio_stats[4], native_audio_stats[5],
                             native_audio_stats[6], native_audio_stats[7], native_audio_stats[8],
                             (unsigned)(native_audio_stats[9] & 0xff), (unsigned)((native_audio_stats[9] >> 8) & 0xffff),
                             (unsigned)(native_audio_stats[10] & 0xffff), (unsigned)((native_audio_stats[10] >> 16) & 0xffff),
                             (unsigned)(native_audio_stats[11] & 0xff), (unsigned)((native_audio_stats[11] >> 8) & 0xffffff),
                             native_audio_stats[12], native_audio_stats[13],
                             native_audio_stats[14], native_audio_stats[15], atxt);
                ringStr(u, ln);
            }
            if (&native_audio_hw_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "AUDHW: gpr=%d tx=%d rx=%d spf=%d op=0x%x st=%d prm=0x%x/%d gcc=%x/%x/%x/%x prm_st=%x/%x/%x/%x\r\n",
                             native_audio_hw_stats[0], native_audio_hw_stats[1], native_audio_hw_stats[2],
                             native_audio_hw_stats[3], (unsigned)native_audio_hw_stats[4], native_audio_hw_stats[5],
                             (unsigned)native_audio_hw_stats[6], native_audio_hw_stats[7],
                             (unsigned)native_audio_hw_stats[8], (unsigned)native_audio_hw_stats[9],
                             (unsigned)native_audio_hw_stats[10], (unsigned)native_audio_hw_stats[11],
                             (unsigned)native_audio_hw_stats[12], (unsigned)native_audio_hw_stats[13],
                             (unsigned)native_audio_hw_stats[14], (unsigned)native_audio_hw_stats[15]);
                ringStr(u, ln);
            }
            if (&native_audio_amp_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "AUDAMP: stg=%u fw=0x%x clk=0x%x scl=0x%x id=%04x/%04x i2s=%04x/%04x ctl=%04x/%04x err=%x/%x wr=%x scan=%x\r\n",
                             native_audio_amp_stats[0], native_audio_amp_stats[1], native_audio_amp_stats[2],
                             native_audio_amp_stats[3], native_audio_amp_stats[4], native_audio_amp_stats[5],
                             native_audio_amp_stats[6], native_audio_amp_stats[7], native_audio_amp_stats[8],
                             native_audio_amp_stats[9], native_audio_amp_stats[10], native_audio_amp_stats[11],
                             native_audio_amp_stats[12], native_audio_amp_stats[13]);
                ringStr(u, ln);
                usb_snprintf(ln, sizeof(ln),
                             "AUDDSP: stg=%u op=%x cfg=%x map=%x prp=%x str=%x mf=%x hdl=0x%x tx=%u dn=%u er=%u tn=%u unm=%u dst=%x fd=%u msk=%x\r\n",
                             native_audio_dsp_stats[0], native_audio_dsp_stats[1], native_audio_dsp_stats[2],
                             native_audio_dsp_stats[3], native_audio_dsp_stats[4], native_audio_dsp_stats[5],
                             native_audio_dsp_stats[6], native_audio_dsp_stats[7], native_audio_dsp_stats[8],
                             native_audio_dsp_stats[9], native_audio_dsp_stats[10], native_audio_dsp_stats[11],
                             native_audio_dsp_stats[12], native_audio_dsp_stats[13], native_audio_dsp_stats[14],
                             native_audio_dsp_stats[15]);
                ringStr(u, ln);
            }
            if (&native_audio_diag_ptr && native_audio_diag_ptr) {
                const volatile PeridotAudioDiag *ad = (const volatile PeridotAudioDiag *)native_audio_diag_ptr;
                uint32_t head = ad->trace_head;
                usb_snprintf(ln, sizeof(ln),
                             "AUDTRC: init=%u cli=%u/%u vol=%u mut=%u trc=%u err=%u last=0x%x\r\n",
                             ad->hal_init_count, ad->hal_add_client, ad->hal_rem_client,
                             ad->hal_vol_sets, ad->hal_mute_sets, head, ad->trace_err_count, ad->hal_last_prop);
                ringStr(u, ln);
                uint32_t cnt = head < 12u ? head : 12u;
                uint32_t start = head - cnt;
                char tln[256];
                int pos = usb_snprintf(tln, sizeof(tln), "AUDTRC_LAST:");
                for (uint32_t ti = 0; ti < cnt && pos < 230; ++ti) {
                    const volatile PeridotAudioTraceEntry *e = &ad->trace[(start + ti) % PERIDOT_AUDIO_TRACE_CAP];
                    char cc[5];
                    fmt4cc(e->sel, cc);
                    pos += usb_snprintf(tln + pos, sizeof(tln) - (size_t)pos, " %u:%u:%s=%x",
                                        e->op & 0xffu, e->obj, cc, e->status);
                }
                usb_snprintf(tln + pos, sizeof(tln) - (size_t)pos, "\r\n");
                ringStr(u, tln);
            }
            if (&native_adreno_pool_stats) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_POOL: cfg=%uMiB got=%uMiB ch=%u st=0x%x wc=0x%x hit=%u miss=%u used=%uMiB peak=%uMiB scat=%u spans=%u imp=%u\r\n",
                             &native_adreno_pool_mib ? native_adreno_pool_mib : 0u,
                             native_adreno_pool_stats[0],
                             &native_adreno_pool_chunks ? native_adreno_pool_chunks : 0u,
                             &native_adreno_pool_status ? native_adreno_pool_status : 0u,
                             &native_adreno_pool_wc ? native_adreno_pool_wc : 0u,
                             native_adreno_pool_stats[1],
                             native_adreno_pool_stats[2],
                             native_adreno_pool_stats[3],
                             native_adreno_pool_stats[4],
                             native_adreno_pool_stats[5],
                             native_adreno_pool_stats[6],
                             native_adreno_pool_stats[7]);
                ringStr(u, ln);
            }
            if (&native_adreno_view_diag) {
                usb_snprintf(ln, sizeof(ln),
                             "GPU_VIEW: calls=%u new=%u hit=%u ref=%u last=0x%x in=%u kept=%u\r\n",
                             native_adreno_view_diag[0], native_adreno_view_diag[1],
                             native_adreno_view_diag[2], native_adreno_view_diag[3],
                             native_adreno_view_diag[4], native_adreno_view_diag[5],
                             &native_adreno_view_kept ? native_adreno_view_kept : 0u);
                ringStr(u, ln);
            }
            if (&native_adreno_mount_fail) {
                usb_snprintf(ln, sizeof(ln), "GPU mount_fail: reason=%u st=0x%x slot=%u total=%u\r\n",
                             native_adreno_mount_fail[0], native_adreno_mount_fail[1],
                             native_adreno_mount_fail[2], native_adreno_mount_fail[3]);
                ringStr(u, ln);
            }
            if (&native_adreno_client_log) {
                for (unsigned k = 0; k < 24u; ++k) {
                    const UsbAdrenoClientRecord &r = native_adreno_client_log[k];
                    if (!r.name[0]) continue;
                    usb_snprintf(ln, sizeof(ln), "  client[%u] %-16s op=%u ref=%u cls=%u slot=%u peak=%uMiB lastRef=0x%x\r\n",
                                 k, r.name, r.opens, r.refused, r.closes, r.slot, r.peak_mib, r.last_refusal);
                    ringStr(u, ln);
                }
            }
            if (&native_adreno_client_text) {
                for (unsigned k = 0; k < 8u; ++k) {
                    const UsbAdrenoClientText &t = native_adreno_client_text[k];
                    if (!t.name[0] && !t.text[0]) continue;
                    usb_snprintf(ln, sizeof(ln), "  text[%u] %-16s: %.63s\r\n", k, t.name, t.text);
                    ringStr(u, ln);
                }
            }
            if (&native_adreno_client_stats) {
                for (unsigned s = 0; s < 16u; ++s) {
                    uint32_t live = native_adreno_client_stats[s][0];
                    uint32_t peak = native_adreno_client_stats[s][1];
                    uint32_t bref = native_adreno_client_stats[s][2];
                    uint32_t lst  = native_adreno_client_stats[s][3];
                    uint32_t pmib = native_adreno_client_stats[s][5];
                    if (live || peak || bref || pmib) {
                        usb_snprintf(ln, sizeof(ln), "  slot[%u] live=%u peak=%u boRef=%u(st=0x%x) peakVA=%uMiB\r\n",
                                     s, live, peak, bref, lst, pmib);
                        ringStr(u, ln);
                    }
                }
            }
            ringStr(u, "--- END GPU/CPU DIAG ---\r\n");
        } else if (c == 'p' || c == 'P') {
            ringStr(u, "\r\n--- LIVE PROFILE ---\r\n");
            if (peridot_live_profile_dump) {
                static char profBuf[12288];
                uint32_t plen = peridot_live_profile_dump(profBuf, sizeof(profBuf));
                if (plen > 0u) ringPush(u, profBuf, plen);
            } else {
                ringStr(u, "[PROFILE] not linked\r\n");
            }
            ringStr(u, "--- END LIVE PROFILE ---\r\n");
        } else if (c == 'b' || c == 'B') {
            ringStr(u, "\r\n--- USER BACKTRACE ---\r\n");
            if (peridot_user_bt_dump) {
                static char btBuf[8192];
                int blen = peridot_user_bt_dump(btBuf, sizeof(btBuf));
                if (blen > 0) ringPush(u, btBuf, (uint32_t)blen);
            } else {
                ringStr(u, "[BT] not linked\r\n");
            }
            ringStr(u, "--- END USER BACKTRACE ---\r\n");
        } else if (c == 'l' || c == 'L') {
            if (peridot_backlight_test_step) {
                int tgt = peridot_backlight_test_step();
                char ln[128];
                usb_snprintf(ln, sizeof(ln), "\r\n[BL_TEST] queued dbv=%d (send [g] to inspect ok/tmo/dsi)\r\n", tgt);
                ringStr(u, ln);
            } else {
                ringStr(u, "\r\n[BL_TEST] not linked\r\n");
            }
        } else if (c == 'a' || c == 'A') {
            ringStr(u, "\r\n--- AUDIO HAL TRACE ---\r\n");
            if (&native_audio_diag_ptr && native_audio_diag_ptr) {
                const volatile PeridotAudioDiag *ad = (const volatile PeridotAudioDiag *)native_audio_diag_ptr;
                uint32_t head = ad->trace_head;
                char ln[160];
                usb_snprintf(ln, sizeof(ln), "init=%u cli=%u/%u start=%u stop=%u io=%u nz=%u pk=%u trc=%u err=%u\r\n",
                             ad->hal_init_count, ad->hal_add_client, ad->hal_rem_client,
                             ad->hal_start_io_count, ad->hal_stop_io_count, ad->hal_io_cycles,
                             ad->hal_io_nonzero, ad->hal_io_peak, head, ad->trace_err_count);
                ringStr(u, ln);
                uint32_t firstN = head < 48u ? head : 48u;
                for (uint32_t ti = 0; ti < firstN; ++ti) {
                    const volatile PeridotAudioTraceEntry *e = &ad->trace[ti];
                    char cc[5];
                    fmt4cc(e->sel, cc);
                    usb_snprintf(ln, sizeof(ln), "  [%2u] op=%u sc=%u obj=%u sel='%s'(0x%08x) st=0x%x\r\n",
                                 ti, e->op & 0xffu, (e->op >> 8) & 0xffu, e->obj, cc, e->sel, e->status);
                    ringStr(u, ln);
                }
                if (head > 48u) {
                    uint32_t tailCap = PERIDOT_AUDIO_TRACE_CAP - 48u;
                    uint32_t tailCnt = (head - 48u) < tailCap ? (head - 48u) : tailCap;
                    uint32_t tailStart = head - tailCnt;
                    for (uint32_t ti = 0; ti < tailCnt; ++ti) {
                        uint32_t idx = tailStart + ti;
                        uint32_t slot = 48u + ((idx - 48u) % tailCap);
                        const volatile PeridotAudioTraceEntry *e = &ad->trace[slot];
                        char cc[5];
                        fmt4cc(e->sel, cc);
                        usb_snprintf(ln, sizeof(ln), "  [%3u] op=%u sc=%u obj=%u sel='%s'(0x%08x) st=0x%x\r\n",
                                     idx, e->op & 0xffu, (e->op >> 8) & 0xffu, e->obj, cc, e->sel, e->status);
                        ringStr(u, ln);
                    }
                }
            } else {
                ringStr(u, "[AUDTRC] diag not ready\r\n");
            }
            ringStr(u, "--- END AUDIO HAL TRACE ---\r\n");
            if (&peridot_audio_log_dump) {
                ringStr(u, "--- AUDIO HAL LOG ---\r\n");
                char *audLogTmp = (char *)IOMalloc(4096u);
                if (audLogTmp) {
                    uint32_t n = peridot_audio_log_dump(audLogTmp, 4096u);
                    if (n > 0u) {
                        ringStr(u, audLogTmp);
                    } else {
                        ringStr(u, "(empty)\r\n");
                    }
                    IOFree(audLogTmp, 4096u);
                }
                ringStr(u, "--- END AUDIO HAL LOG ---\r\n");
            }
        } else if (c == 't') {
            if (&peridot_audioreach_trigger_tone) peridot_audioreach_trigger_tone(1000u);
            ringStr(u, "\r\n[AUDDSP] Triggered 1000ms 440Hz (-12dBFS) test tone\r\n");
        } else if (c == 'T') {
            if (&peridot_audioreach_trigger_tone_loud) peridot_audioreach_trigger_tone_loud(1000u);
            ringStr(u, "\r\n[AUDDSP] Triggered 1000ms 440Hz LOUD (-2.5dBFS) test tone\r\n");
        } else if (c == 'i') {
            uint16_t rl[8], rr[8];
            if (&peridot_audioreach_dump_amps) {
                peridot_audioreach_dump_amps(rl, rr);
                char ibuf[192];
                snprintf(ibuf, sizeof(ibuf),
                         "\r\n[AUDAMP 0x34] 00=%04x 01=%04x 02=%04x 04=%04x 05=%04x 06=%04x 07=%04x 08=%04x\r\n"
                         "[AUDAMP 0x35] 00=%04x 01=%04x 02=%04x 04=%04x 05=%04x 06=%04x 07=%04x 08=%04x\r\n",
                         rl[0], rl[1], rl[2], rl[3], rl[4], rl[5], rl[6], rl[7],
                         rr[0], rr[1], rr[2], rr[3], rr[4], rr[5], rr[6], rr[7]);
                ringStr(u, ibuf);
            }
        } else if (c == 'r' || c == 'R') {
            /* PERIDOT_F472_WCD937X: 'r' queues the probe on the audio worker, 'R' only prints the last snapshot */
            if (c == 'r') {
                if (&peridot_audioreach_probe_wcd937x) {
                    peridot_audioreach_probe_wcd937x();
                    ringStr(u, "\r\n[F472] WCD937x probe queued on audio worker; press R in ~2 s\r\n");
                } else {
                    ringStr(u, "\r\n[F472] WCD937x probe not linked\r\n");
                }
            }
            if (&peridot_audioreach_wcd_status_text) {
                char *wb = (char *)IOMalloc(1536u);
                if (wb) {
                    uint32_t wn = peridot_audioreach_wcd_status_text(wb, 1536u);
                    if (wn > 0u) ringStr(u, wb);
                    IOFree(wb, 1536u);
                }
            }
        } else if (c == 'k') {
            ringStr(u, "\r\n--- POWER / STANDBY DIAG (f294) ---\r\n");
            if (peridot_thermal_status_text) {
                char thl[256];
                if (peridot_thermal_status_text(thl, sizeof(thl)) > 0u) {
                    ringStr(u, thl);
                    ringStr(u, "\r\n");
                }
            }
            if (peridot_thermal_dump_all_sensors) {
                char *tsBuf = (char *)IOMalloc(2048u);
                if (tsBuf) {
                    uint32_t tn = peridot_thermal_dump_all_sensors(tsBuf, 2048u);
                    if (tn > 0u) ringPush(u, tsBuf, tn);
                    IOFree(tsBuf, 2048u);
                }
            }
            char pln[256];
            if (peridot_power_status_text) {
                if (peridot_power_status_text(pln, sizeof(pln)) > 0u) {
                    ringStr(u, pln);
                    ringStr(u, "\r\n");
                }
            } else {
                ringStr(u, "PM: not linked\r\n");
            }
            if (peridot_cpufreq_status_text) {
                if (peridot_cpufreq_status_text(pln, sizeof(pln)) > 0u) {
                    ringStr(u, pln);
                    ringStr(u, "\r\n");
                }
            }
            if (&native_battery_stats && native_battery_stats[0] >= 4) {
                int32_t mv = native_battery_stats[2];
                int32_t ma = native_battery_stats[3];
                int32_t mw = (mv * ma) / 1000;
                usb_snprintf(pln, sizeof(pln),
                             "BATT_PWR: pct=%d%% mv=%d ma=%d pwr=%dmW temp=%d ext=%u dispOff=%u(off=%u,on=%u)\r\n",
                             native_battery_stats[1], mv, ma, mw, native_battery_stats[4],
                             (unsigned)native_battery_stats[10],
                             (&peridot_display_off ? peridot_display_off : 0u),
                             (&peridot_display_off_count ? peridot_display_off_count : 0u),
                             (&peridot_display_on_count ? peridot_display_on_count : 0u));
                ringStr(u, pln);
            }
            if (&native_wall_charger_stats && native_wall_charger_stats[0] > 0) {
                uint32_t wf = static_cast<uint32_t>(native_wall_charger_stats[10]);
                usb_snprintf(pln, sizeof(pln),
                             "WALL: vbus=%dmV ibus=%dmA icl=%dmA ma=%dmA adap=%d real=%d xm=%d fast=%d pmax=%dW apdo=%dW flg=0x%x ccl=%d fcc=%dmA temp=%d max=%dmV/%dmA\r\n",
                             native_wall_charger_stats[0], native_wall_charger_stats[1],
                             native_wall_charger_stats[2], native_wall_charger_stats[3],
                             native_wall_charger_stats[4], native_wall_charger_stats[5],
                             native_wall_charger_stats[6], native_wall_charger_stats[7],
                             native_wall_charger_stats[8], native_wall_charger_stats[9],
                             wf, native_wall_charger_stats[11], native_wall_charger_stats[12],
                             native_wall_charger_stats[13], native_wall_charger_stats[14],
                             native_wall_charger_stats[15]);
                ringStr(u, pln);
            }
            if (peridot_battery_vdm_status_text) {
                char vtxt[224];
                if (peridot_battery_vdm_status_text(vtxt, sizeof(vtxt)) > 0u) {
                    ringStr(u, vtxt);
                    ringStr(u, "\r\n");
                }
            }
            usb_snprintf(pln, sizeof(pln),
                         "POLL_MS: touch=%u batt=%u usb=%u | PANEL_DCS: mode=%u off=%u on=%u fail=%u isOff=%u\r\n",
                         (&native_touch_poll_ms ? native_touch_poll_ms : 0u),
                         (&native_battery_poll_ms ? native_battery_poll_ms : 0u),
                         native_usb_poll_ms,
                         (&peridot_panel_off_mode ? peridot_panel_off_mode : 0u),
                         (&peridot_panel_dcs_stats ? peridot_panel_dcs_stats[0] : 0u),
                         (&peridot_panel_dcs_stats ? peridot_panel_dcs_stats[1] : 0u),
                         (&peridot_panel_dcs_stats ? peridot_panel_dcs_stats[2] : 0u),
                         (&peridot_panel_dcs_stats ? peridot_panel_dcs_stats[3] : 0u));
            ringStr(u, pln);
            usb_snprintf(pln, sizeof(pln),
                         "IOMFB_PM: setPowerState(off=%u,on=%u) applyState(off=%u,on=%u,trOff=%u,trOn=%u) BT_HAL_MASK(rc=%d,pr=%d)\r\n",
                         (&peridot_disp_pm_calls ? peridot_disp_pm_calls[0] : 0u),
                         (&peridot_disp_pm_calls ? peridot_disp_pm_calls[1] : 0u),
                         (&peridot_disp_state_calls ? peridot_disp_state_calls[0] : 0u),
                         (&peridot_disp_state_calls ? peridot_disp_state_calls[1] : 0u),
                         (&peridot_disp_state_calls ? peridot_disp_state_calls[2] : 0u),
                         (&peridot_disp_state_calls ? peridot_disp_state_calls[3] : 0u),
                         (&native_bt_hal_mask_rc ? native_bt_hal_mask_rc : -99),
                         (&native_bt_hal_mask_probe ? native_bt_hal_mask_probe : -99));
            ringStr(u, pln);
            usb_snprintf(pln, sizeof(pln),
                         "WIFI_PS: en=%u cur=%u on=%u off=%u err=%d | PSCI: ver=0x%x suspFeat=0x%x\r\n",
                         (&peridot_wifi_ps_stats ? peridot_wifi_ps_stats[0] : 0u),
                         (&peridot_wifi_ps_stats ? peridot_wifi_ps_stats[1] : 0u),
                         (&peridot_wifi_ps_stats ? peridot_wifi_ps_stats[2] : 0u),
                         (&peridot_wifi_ps_stats ? peridot_wifi_ps_stats[3] : 0u),
                         (&peridot_wifi_ps_stats ? (int)peridot_wifi_ps_stats[4] : -99),
                         (&peridot_psci_info ? peridot_psci_info[0] : 0u),
                         (&peridot_psci_info ? peridot_psci_info[1] : 0u));
            ringStr(u, pln);
            usb_snprintf(pln, sizeof(pln),
                         "CPU_HP: en=%u offMask=0x%x off=%u on=%u psciOff=%u psciRes=%u rc=%d/%d | BATT_UPD=%u\r\n",
                         (&peridot_cpu_hp_stats ? peridot_cpu_hp_stats[0] : 0u),
                         (&peridot_cpu_hp_stats ? peridot_cpu_hp_stats[1] : 0u),
                         (&peridot_cpu_hp_stats ? peridot_cpu_hp_stats[2] : 0u),
                         (&peridot_cpu_hp_stats ? peridot_cpu_hp_stats[3] : 0u),
                         (&armcpu_psci_off_cnt ? armcpu_psci_off_cnt : 0u),
                         (&armcpu_psci_resume_cnt ? armcpu_psci_resume_cnt : 0u),
                         (&peridot_cpu_hp_stats ? (int)peridot_cpu_hp_stats[4] : -99),
                         (&peridot_cpu_hp_stats ? (int)peridot_cpu_hp_stats[5] : -99),
                         (&native_battery_upd_cnt ? native_battery_upd_cnt : 0u));
            ringStr(u, pln);
            if (&peridot_sb_diag_text && peridot_sb_diag_text[0] != '\0') {
                usb_snprintf(pln, sizeof(pln), "SB_DIAG: %s\r\n", peridot_sb_diag_text);
                ringStr(u, pln);
            }
            if (proc_find && proc_rele && proc_task && peridot_sample_task_bt) {
                struct UsbBtThr {
                    uint32_t state, pri, nframes, _pad;
                    uint64_t pc, lr, fp;
                    uint64_t frames[20];
                };
                void *lp = proc_find(1);
                if (lp) {
                    void *ltk = proc_task(lp);
                    UsbBtThr thrs[4];
                    bzero(thrs, sizeof(thrs));
                    uint64_t lslide = 0;
                    uint32_t nthr = ltk ? peridot_sample_task_bt(ltk, thrs, 4u, &lslide) : 0u;
                    proc_rele(lp);
                    usb_snprintf(pln, sizeof(pln), "LAUNCHD_BT[1]: slide=0x%llx (%u thr)\r\n",
                                 (unsigned long long)lslide, nthr);
                    ringStr(u, pln);
                    for (uint32_t ti = 0; ti < nthr && ti < 4u; ++ti) {
                        char bbuf[256];
                        int bp = usb_snprintf(bbuf, sizeof(bbuf), "  t%u(st=%x,p=%u) pc=%llx lr=%llx bt=",
                                              ti, thrs[ti].state, thrs[ti].pri,
                                              (unsigned long long)(thrs[ti].pc & 0xfffffffffULL),
                                              (unsigned long long)(thrs[ti].lr & 0xfffffffffULL));
                        for (uint32_t fi = 0; fi < thrs[ti].nframes && fi < 10u && bp > 0 && bp + 20 < (int)sizeof(bbuf); ++fi) {
                            bp += usb_snprintf(bbuf + bp, sizeof(bbuf) - (size_t)bp, "%s%llx",
                                               fi ? "," : "", (unsigned long long)(thrs[ti].frames[fi] & 0xfffffffffULL));
                        }
                        ringStr(u, bbuf);
                        ringStr(u, "\r\n");
                    }
                }
            }
            ringStr(u, "--- END POWER / STANDBY DIAG ---\r\n");
        } else if (c == 'K') {
            if (peridot_power_toggle_enabled) {
                uint32_t en = peridot_power_toggle_enabled();
                char pln[96];
                usb_snprintf(pln, sizeof(pln), "\r\n[PM] dynamic power manager toggled -> en=%u\r\n", en);
                ringStr(u, pln);
            } else {
                ringStr(u, "\r\n[PM] not linked\r\n");
            }
        } else if (c == 'o') {
            if (peridot_backlight_test_dcs28_29) {
                int rc = peridot_backlight_test_dcs28_29();
                char pln[128];
                usb_snprintf(pln, sizeof(pln), "\r\n[PANEL_DCS] queued 0x28(Off 1.5s)->0x29(On) test rc=%d (send [k] to inspect)\r\n", rc);
                ringStr(u, pln);
            } else {
                ringStr(u, "\r\n[PANEL_DCS] not linked\r\n");
            }
        } else if (c == 'x' || c == 'X') {
            if (peridot_thermal_toggle_mitigation) {
                uint32_t en = peridot_thermal_toggle_mitigation();
                char pln[96];
                usb_snprintf(pln, sizeof(pln), "\r\n[TSENS] thermal mitigation toggled -> en=%u\r\n", en);
                ringStr(u, pln);
            } else {
                ringStr(u, "\r\n[TSENS] not linked\r\n");
            }
        } else if (c == 'O') {
            if (peridot_backlight_toggle_panel_off_mode) {
                uint32_t md = peridot_backlight_toggle_panel_off_mode();
                char pln[112];
                usb_snprintf(pln, sizeof(pln), "\r\n[PANEL_DCS] auto 0x28/0x29 on screen blank toggled -> mode=%u\r\n", md);
                ringStr(u, pln);
            } else {
                ringStr(u, "\r\n[PANEL_DCS] not linked\r\n");
            }
        } else if (c == 'P') {
            if (peridot_cpu_hotplug_toggle) {
                uint32_t en = peridot_cpu_hotplug_toggle();
                char pln[96];
                usb_snprintf(pln, sizeof(pln), "\r\n[CPU_HP] standby big-core PSCI hotplug toggled -> en=%u\r\n", en);
                ringStr(u, pln);
            } else {
                ringStr(u, "\r\n[CPU_HP] not linked\r\n");
            }
        } else if (c == 'z') {
            /* PERIDOT_F310_WCN6750_BT: dump WCN6750 Bluetooth status & bring-up/BLE log */
            char st[256];
            if (peridot_bt_status_text) {
                uint32_t sl = peridot_bt_status_text(st, sizeof(st));
                ringStr(u, "\r\n--- BT STATUS ---\r\n");
                if (sl > 0u) ringPush(u, st, sl);
                ringStr(u, "\r\n");
            }
            if (&peridot_rt_cpu_runs) {
                char rtl[160];
                int rn = usb_snprintf(rtl, sizeof(rtl),
                    "RT_CPU-f362: e=(%u,%u,%u) g=(%u,%u,%u,%u) x4=%u\r\n",
                    peridot_rt_cpu_runs[0], peridot_rt_cpu_runs[1], peridot_rt_cpu_runs[2],
                    peridot_rt_cpu_runs[3], peridot_rt_cpu_runs[4], peridot_rt_cpu_runs[5], peridot_rt_cpu_runs[6],
                    peridot_rt_cpu_runs[7]);
                if (rn > 0) ringPush(u, rtl, static_cast<size_t>(rn));
            }
            if (&peridot_fg_cpu_runs) {
                char fgl[192];
                uint32_t fgDef = (&peridot_fg_big_defer) ? peridot_fg_big_defer : 0u;
                uint32_t fgEv  = (&peridot_fg_a520_evict) ? peridot_fg_a520_evict : 0u;
                int fn = usb_snprintf(fgl, sizeof(fgl),
                    "FG_CPU-f365: e=(%u,%u,%u) g=(%u,%u,%u,%u) x4=%u def=%u evict=%u\r\n",
                    peridot_fg_cpu_runs[0], peridot_fg_cpu_runs[1], peridot_fg_cpu_runs[2],
                    peridot_fg_cpu_runs[3], peridot_fg_cpu_runs[4], peridot_fg_cpu_runs[5], peridot_fg_cpu_runs[6],
                    peridot_fg_cpu_runs[7], fgDef, fgEv);
                if (fn > 0) ringPush(u, fgl, static_cast<size_t>(fn));
            }
            if (peridot_thermal_status_text) {
                char thl[256];
                uint32_t thn = peridot_thermal_status_text(thl, sizeof(thl));
                if (thn > 0u) { ringPush(u, thl, thn); ringStr(u, "\r\n"); }
            }
            if (peridot_bt_spatial_diag_text) {
                char *sd = reinterpret_cast<char *>(IOMallocData(8192u));
                if (sd) {
                    uint32_t sdl = peridot_bt_spatial_diag_text(sd, 8192u);
                    if (sdl > 0u) { ringPush(u, sd, sdl); ringStr(u, "\r\n"); }
                    IOFreeData(sd, 8192u);
                }
            }
            if (peridot_bt_crash_scan_text) {
                char *cs = reinterpret_cast<char *>(IOMallocData(2048u));
                if (cs) {
                    uint32_t csl = peridot_bt_crash_scan_text(cs, 2048u);
                    if (csl > 0u) { ringPush(u, cs, csl); ringStr(u, "\r\n"); }
                    IOFreeData(cs, 2048u);
                }
            }
            if (peridot_bt_get_log) {
                uint32_t blen = 0;
                const char *blog = peridot_bt_get_log(&blen);
                char hdr[96];
                usb_snprintf(hdr, sizeof(hdr), "--- BT LOG (%u B) ---\r\n", blen);
                ringStr(u, hdr);
                if (blog && blen > 0u) ringPush(u, blog, blen);
                ringStr(u, "--- END BT LOG ---\r\n");
            } else {
                ringStr(u, "\r\n[BT] module not linked\r\n");
            }
        } else if (c == 'Z') {
            if (peridot_bt_trigger_scan) {
                int rc = peridot_bt_trigger_scan(3000u);
                char ln[96];
                usb_snprintf(ln, sizeof(ln), "\r\n[BT] Triggered 3000ms active BLE scan (rc=%d); press [z] in 3s\r\n", rc);
                ringStr(u, ln);
            } else {
                ringStr(u, "\r\n[BT] module not linked\r\n");
            }
        } else if (c == 'I') {
            /* PERIDOT_F347_SENSOR_SSC: dump ADSP QSH/SSC sensor status, QRTR services & log */
            char st[320];
            if (peridot_sensor_status_text) {
                uint32_t sl = peridot_sensor_status_text(st, sizeof(st));
                ringStr(u, "\r\n--- SENSOR STATUS ---\r\n");
                if (sl > 0u) ringPush(u, st, sl);
                ringStr(u, "\r\n");
            }
            if (peridot_sensor_get_log) {
                uint32_t llen = 0;
                const char *slog = peridot_sensor_get_log(&llen);
                char hdr[96];
                usb_snprintf(hdr, sizeof(hdr), "--- SENSOR LOG (%u B) ---\r\n", llen);
                ringStr(u, hdr);
                if (slog && llen > 0u) ringPush(u, slog, llen);
                ringStr(u, "--- END SENSOR LOG ---\r\n");
            } else {
                ringStr(u, "\r\n[SNS] module not linked\r\n");
            }
            if (&native_hid_as_ok) {
                char hss[320];
                usb_snprintf(hss, sizeof(hss),
                             "--- HID SENSOR BRIDGE ---\r\nHID_SNS-f356: as=%u(ev=%u,op=%u) gs=%u(ev=%u,op=%u) os=%u(ev=%u,op=%u) ori=%u(chg=%u,rep=%u,hr=0x%x,ts=0x%x) arep=%u(hr=0x%x) grep=%u(hr=0x%x) A=(%d,%d,%d)mg G=(%d,%d,%d)mdps\r\n",
                             native_hid_as_ok, native_hid_as_evdrv, native_hid_as_open,
                             native_hid_gs_ok, native_hid_gs_evdrv, native_hid_gs_open,
                             native_hid_os_ok, native_hid_os_evdrv, native_hid_os_open,
                             native_hid_cur_orient, (&native_hid_orient_changes ? native_hid_orient_changes : 0u),
                             native_hid_orient_reports, (unsigned)native_hid_last_ohr,
                             (&native_hid_orient_ts_lo ? native_hid_orient_ts_lo : 0u),
                             native_hid_accel_reports, (unsigned)native_hid_last_ahr,
                             native_hid_gyro_reports, (unsigned)native_hid_last_ghr,
                             native_hid_last_ax, native_hid_last_ay, native_hid_last_az,
                             native_hid_last_gx, native_hid_last_gy, native_hid_last_gz);
                ringStr(u, hss);
                if (peridot_hid_orient_hist_text) {
                    char ohs[256];
                    uint32_t ol = peridot_hid_orient_hist_text(ohs, sizeof(ohs));
                    if (ol > 0u) { ringPush(u, ohs, ol); ringStr(u, "\r\n"); }
                }
                if (&native_hid_als_ok) {
                    char aps[352];
                    usb_snprintf(aps, sizeof(aps),
                                 "ALS_PRX-f528: als=%u(ev=%u,op=%u,rep=%u/%u,hr=0x%x,lux=%u,raw=%u/%u,apl=%u) "
                                 "prx=%u(ev=%u,op=%u,md=%u,sp=%u,rep=%u/%u,hr=0x%x,near=%u,rsn=0x%x) "
                                 "palm=%u(cmd=%u,cnt=%u) dbv=%d/%d off=%u\r\n",
                                 native_hid_als_ok,
                                 (&native_hid_als_evdrv ? native_hid_als_evdrv : 0u),
                                 (&native_hid_als_open ? native_hid_als_open : 0u),
                                 (&native_hid_als_reports ? native_hid_als_reports : 0u),
                                 (&native_hid_als_ev_dispatched ? native_hid_als_ev_dispatched : 0u),
                                 (unsigned)(&native_hid_last_alshr ? native_hid_last_alshr : 0),
                                 (&native_hid_cur_lux ? native_hid_cur_lux : 0u),
                                 (&native_hid_als_ch0 ? native_hid_als_ch0 : 0u),
                                 (&native_hid_als_ch1 ? native_hid_als_ch1 : 0u),
                                 (&native_sns_als_apl ? native_sns_als_apl : 1000u),
                                 (&native_hid_prx_ok ? native_hid_prx_ok : 0u),
                                 (&native_hid_prx_evdrv ? native_hid_prx_evdrv : 0u),
                                 (&native_hid_prx_open ? native_hid_prx_open : 0u),
                                 (&native_hid_prx_mode ? native_hid_prx_mode : 0u),
                                 (&native_hid_prx_sp_cnt ? native_hid_prx_sp_cnt : 0u),
                                 (&native_hid_prx_reports ? native_hid_prx_reports : 0u),
                                 (&native_hid_prx_ev_dispatched ? native_hid_prx_ev_dispatched : 0u),
                                 (unsigned)(&native_hid_last_prxhr ? native_hid_last_prxhr : 0),
                                 (&native_hid_cur_prox ? native_hid_cur_prox : 0u),
                                 (&native_hid_prx_reason ? native_hid_prx_reason : 0u),
                                 (&native_touch_palm ? native_touch_palm : 0u),
                                 (&native_touch_palm_cmd_ok ? native_touch_palm_cmd_ok : 0u),
                                 (&native_touch_palm_cnt ? native_touch_palm_cnt : 0u),
                                 (&native_backlight_stats ? native_backlight_stats[3] : -1),
                                 (&native_backlight_stats ? native_backlight_stats[4] : -1),
                                 (&peridot_display_off ? peridot_display_off : 0u));
                    ringStr(u, aps);
                }
            }
            if (peridot_fastrpc_status_text) {
                char fst[320];
                uint32_t fsl = peridot_fastrpc_status_text(fst, sizeof(fst));
                ringStr(u, "--- FASTRPC STATUS ---\r\n");
                if (fsl > 0u) ringPush(u, fst, fsl);
                ringStr(u, "\r\n");
            }
            if (peridot_fastrpc_get_log) {
                uint32_t flen = 0;
                const char *flog = peridot_fastrpc_get_log(&flen);
                char fhdr[96];
                usb_snprintf(fhdr, sizeof(fhdr), "--- FASTRPC LOG (%u B) ---\r\n", flen);
                ringStr(u, fhdr);
                if (flog && flen > 0u) ringPush(u, flog, flen);
                ringStr(u, "--- END FASTRPC LOG ---\r\n");
            }
            if (peridot_iris_status_text) {
                char ist[320];
                uint32_t isl = peridot_iris_status_text(ist, sizeof(ist));
                ringStr(u, "--- IRIS STATUS ---\r\n");
                if (isl > 0u) ringPush(u, ist, isl);
                ringStr(u, "\r\n");
            }
            if (peridot_iris_get_log) {
                uint32_t ilen = 0;
                const char *ilog = peridot_iris_get_log(&ilen);
                char ihdr[96];
                usb_snprintf(ihdr, sizeof(ihdr), "--- IRIS LOG (%u B) ---\r\n", ilen);
                ringStr(u, ihdr);
                if (ilog && ilen > 0u) ringPush(u, ilog, ilen);
                ringStr(u, "--- END IRIS LOG ---\r\n");
            }
        } else if (c == 'V') {
            if (peridot_iris_step) {
                int irc = peridot_iris_step();
                char hdr[96];
                usb_snprintf(hdr, sizeof(hdr), "\r\n[IRIS] step rc=%d\r\n", irc);
                ringStr(u, hdr);
                if (peridot_iris_status_text) {
                    char ist[320];
                    uint32_t isl = peridot_iris_status_text(ist, sizeof(ist));
                    if (isl > 0u) { ringPush(u, ist, isl); ringStr(u, "\r\n"); }
                }
                if (peridot_iris_get_log) {
                    uint32_t ilen = 0;
                    const char *ilog = peridot_iris_get_log(&ilen);
                    ringStr(u, "--- IRIS LOG ---\r\n");
                    if (ilog && ilen > 0u) ringPush(u, ilog, ilen);
                    ringStr(u, "--- END IRIS LOG ---\r\n");
                }
            } else {
                ringStr(u, "\r\n[IRIS] step not linked\r\n");
            }
        } else if (c == 'Q') {
            if (peridot_mpss_status_text) {
                char mst[768]; // F459: keep en1 TX/RX in long-running MPSS snapshots.
                uint32_t msl = peridot_mpss_status_text(mst, sizeof(mst));
                ringStr(u, "\r\n--- MPSS STATUS ---\r\n");
                if (msl > 0u) ringPush(u, mst, msl);
                ringStr(u, "\r\n");
            }
            if (peridot_mpss_get_log) {
                uint32_t mlen = 0;
                const char *mlog = peridot_mpss_get_log(&mlen);
                char mhdr[96];
                usb_snprintf(mhdr, sizeof(mhdr), "--- MPSS LOG (%u B) ---\r\n", mlen);
                ringStr(u, mhdr);
                if (mlog && mlen > 0u) ringPush(u, mlog, mlen);
                ringStr(u, "--- END MPSS LOG ---\r\n");
            }
        } else if (c == 'C') {
            ringStr(u, "\r\n--- CELLULAR THREAD TRACE ---\r\n");
            if (peridot_baseband_trace_dump) {
                char *ccTraceBuf = static_cast<char *>(IOMallocData(32768u));
                if (ccTraceBuf) {
                    uint32_t clen = peridot_baseband_trace_dump(ccTraceBuf, 32768u);
                    if (clen > 0u) ringPush(u, ccTraceBuf, clen);
                    IOFreeData(ccTraceBuf, 32768u);
                }
            } else {
                ringStr(u, "[CC_TRACE] not linked\r\n");
            }
            ringStr(u, "--- END CELLULAR THREAD TRACE ---\r\n");
        } else if (c == '1' || c == '2' || c == '3' || c == '4') {
            if (peridot_mpss_step) {
                int stp = (int)(c - '0');
                int mrc = peridot_mpss_step(stp);
                char mhdr[96];
                usb_snprintf(mhdr, sizeof(mhdr), "\r\n[MPSS] step %d queued rc=%d\r\n", stp, mrc);
                ringStr(u, mhdr);
            }
        } else if (c == 'q') {
            if (peridot_mpss_trigger_online) {
                int mrc = peridot_mpss_trigger_online();
                char mhdr[96];
                usb_snprintf(mhdr, sizeof(mhdr), "\r\n[MPSS] trigger ONLINE rc=%d\r\n", mrc);
                ringStr(u, mhdr);
            }
        } else if (c == 'J') {
            if (peridot_sensor_reprobe) {
                int rc = peridot_sensor_reprobe();
                char ln[96];
                usb_snprintf(ln, sizeof(ln), "\r\n[SNS] Triggered SUID reprobe (rc=%d); press [I] in 2s\r\n", rc);
                ringStr(u, ln);
            } else {
                ringStr(u, "\r\n[SNS] module not linked\r\n");
            }
        } else if (c == 'D') {
            u->diagDumpReq = 1u;
            ringStr(u, "\r\n[OSLOG-f357] queued full os_log dump...\r\n");
        } else if (c == 'd') {
            u->diagDumpReq = 2u;
            ringStr(u, "\r\n[OSLOG-f357] queued os_log dir list...\r\n");
        } else if (c == 'F') {
            u->diagDumpReq = 3u;
            ringStr(u, "\r\n[OSLOG-f443] queued full-boot os_log dump (Persist 12M + Special 2M)...\r\n");
        } else if (c == 'U') {
            usbLinkSnapshot(u, "cmd");
            char hdr[160];
            usb_snprintf(hdr, sizeof(hdr),
                         "\r\n--- USB LINK (up=%u loss=%u try=%u re=%u phy=%u txst=%u sav=%u er=%d %uB) ---\r\n",
                         u->linkUp ? 1u : 0u, u->linkLosses, u->linkTries, u->reattachCount,
                         u->phyResetCount, u->txStallCount, u->linkLogSaved ? 1u : 0u,
                         (int)u->linkLogLastErr, u->linkLogUsed);
            ringStr(u, hdr);
            if (u->linkLogUsed > 0u) ringPush(u, u->linkLog, u->linkLogUsed);
            ringStr(u, "--- END USB LINK ---\r\n");
        } else if (c == 'u') {
            u->manualReattachReq = 1u;
            u->manualReattachDelay = 50u;
            ringStr(u, "\r\n[USB-LINK] queued soft re-attach...\r\n");
        } else if (c == 'y') {
            u->manualReattachReq = 2u;
            u->manualReattachDelay = 50u;
            ringStr(u, "\r\n[USB-LINK] queued DWC3+PHYSOFTRST re-attach...\r\n");
        } else if (c == '!') {
            if (&boot_reset_bootloader) {
                ringStr(u, "\r\n[RESET] queued boot_reset_bootloader()...\r\n");
                gUsbRebootFastbootReq = 1u;
            } else {
                ringStr(u, "\r\n[RESET] boot_reset_bootloader not linked\r\n");
            }
        } else if (c == '6') {
            runProbe16k(false);
            emitProbe16kFull(u);
        } else if (c == 'h' || c == 'H' || c == '?') {
            ringStr(u, "\r\nPeridot XNU USB Console commands: [s]=status [g]=gpu/cpu diag [k]=power/standby diag [K]=toggle PM [P]=toggle CPU hotplug [o]=test DCS 0x28/0x29 [O]=toggle auto panel-off [p]=live profile [b]=user backtrace [l]=backlight test [a]=audio HAL trace [i]=amp regs [t/T]=440Hz tone [e]=early log [m]=dmesg [w]=WiFi log [z]=BT log [Z]=BLE scan [I]=sensor/IMU log [J]=sensor reprobe [F]=boot-head os_log [r]=WCD937x probe [R]=WCD937x status [6]=16K page probe [U]=usb link log [u]=soft reattach [y]=phy reset [!]=reboot fastboot [h]=help\r\n");
        }
    }
}

static void handleDeviceEvent(UsbConsoleState *u, uint32_t ev) {
    uint32_t evType = (ev >> 8) & 0xfu;
    if (evType == 1u) {
        /* USB Reset */
        u->rstCount++;
        u->attachStartSec = uptimeSec(u);
        configureDataEndpoints(u, false);
        uint32_t dcfg = r32(u->dwc, kDcfg) & ~(0x7fu << 3);
        w32(u->dwc, kDcfg, dcfg);
        if (u->ep0InBusy) {
            dwcEndXfer(u, kEp0In, u->ep0InRsc);
            u->ep0InBusy = false; u->ep0InRsc = 0;
        }
        if (u->ep0OutBusy && u->ep0Phase != kEp0Setup) {
            dwcEndXfer(u, kEp0Out, u->ep0OutRsc);
            u->ep0OutBusy = false; u->ep0OutRsc = 0;
        }
        if (!u->ep0OutBusy) {
            ep0ArmSetup(u);
        }
    } else if (evType == 2u) {
        /* Connect Done */
        uint32_t dsts = r32(u->dwc, kDsts);
        u->speed = dsts & 7u;
        uint32_t mps = (u->speed == 4u) ? 512u : 64u;
        /* Update EP0 OUT/IN MPS via MODIFY */
        uint32_t p0_o = (2u << 30) | (mps << 3);
        uint32_t p1_o = (1u << 8) | (1u << 10) | (kEp0Out << 25);
        dwcEpCmd(u, kEp0Out, kCmdDepCfg, p0_o, p1_o, 0);
        uint32_t p0_i = (2u << 30) | (mps << 3);
        uint32_t p1_i = (1u << 8) | (1u << 10) | (kEp0In << 25);
        dwcEpCmd(u, kEp0In, kCmdDepCfg, p0_i, p1_i, 0);
    } else if (evType == 0u) {
        /* Disconnect */
        configureDataEndpoints(u, false);
    }
}

static void handleEpEvent(UsbConsoleState *u, uint32_t ev) {
    uint32_t ep = (ev >> 1) & 0x1fu;
    uint32_t evType = (ev >> 6) & 0xfu;
    uint32_t evStat = (ev >> 12) & 0xfu;

    if (ep == kEp0Out) {
        if (evType == 1u) { /* XferComplete */
            u->ep0OutBusy = false; u->ep0OutRsc = 0;
            if (u->ep0Phase == kEp0Setup) {
                handleSetup(u);
            } else if (u->ep0Phase == kEp0DataOut) {
                cacheInv(u->dmaVirt + kEp0DataOff, 64u);
                memcpy(u->lineCoding, u->dmaVirt + kEp0DataOff, 7u);
                u->ep0Phase = kEp0StatusIn;
            } else if (u->ep0Phase == kEp0StatusOut) {
                ep0ArmSetup(u);
            }
        } else if (evType == 3u) { /* XferNotReady */
            if ((evStat & 3u) == 2u && u->ep0Phase == kEp0StatusOut && !u->ep0OutBusy) {
                u->ep0OutBusy = dwcStartTrb(u, kEp0Out, kTrbEp0Out, u->dmaPhys + kEp0DataOff, 0u, kTrbCtrlStatus3, &u->ep0OutRsc);
            }
        }
    } else if (ep == kEp0In) {
        if (evType == 1u) { /* XferComplete */
            u->ep0InBusy = false; u->ep0InRsc = 0;
            if (u->ep0Phase == kEp0DataIn) {
                u->ep0Phase = kEp0StatusOut;
            } else if (u->ep0Phase == kEp0StatusIn) {
                ep0ArmSetup(u);
            }
        } else if (evType == 3u) { /* XferNotReady */
            if ((evStat & 3u) == 2u && u->ep0Phase == kEp0StatusIn && !u->ep0InBusy) {
                uint32_t ctl = u->ep0ThreeStage ? kTrbCtrlStatus3 : kTrbCtrlStatus2;
                u->ep0InBusy = dwcStartTrb(u, kEp0In, kTrbEp0In, u->dmaPhys + kEp0DataOff, 0u, ctl, &u->ep0InRsc);
            }
        }
    } else if (ep == kEp2In) {
        if (evType == 1u) {
            u->ep2InBusy = false;
            u->ep2InRsc = 0;
            u->ep2InStartMs = 0ULL;
        }
    } else if (ep == kEp2Out) {
        if (evType == 1u) {
            u->ep2OutBusy = false;
            u->ep2OutRsc = 0;
            cacheInv(u->dmaVirt + kTrbEp2Out, sizeof(Dwc3Trb));
            Dwc3Trb *trb = reinterpret_cast<Dwc3Trb *>(u->dmaVirt + kTrbEp2Out);
            uint32_t rem = trb->size & 0x00ffffffu;
            uint32_t got = (rem <= kBulkRxMax) ? (kBulkRxMax - rem) : 0u;
            if (got > 0u) {
                cacheInv(u->dmaVirt + kBulkRxOff, got);
                handleRxBytes(u, u->dmaVirt + kBulkRxOff, got);
            }
            ep2ArmRx(u);
        }
    }
}

static void pollEvents(UsbConsoleState *u) {
    for (uint32_t rounds = 0; rounds < 16u; ++rounds) {
        uint32_t cnt = r32(u->dwc, kGevntCnt0) & 0xfffcu;
        if (!cnt) break;
        if (cnt > kEvtBufSize) cnt = kEvtBufSize;
        cacheInv(u->dmaVirt + kEvtBufOff, kEvtBufSize);
        uint32_t n = cnt / 4u;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t ev = *reinterpret_cast<uint32_t *>(u->dmaVirt + kEvtBufOff + u->evtHead);
            u->evtHead = (u->evtHead + 4u) % kEvtBufSize;
            u->evtCount++;
            if (ev & 1u) handleDeviceEvent(u, ev);
            else         handleEpEvent(u, ev);
        }
        w32(u->dwc, kGevntCnt0, n * 4u);
    }
}

static void pumpTx(UsbConsoleState *u) {
    if (!u->configured || !u->dtr || u->ep2InBusy) return;
    if (u->rHead == u->rTail) return;
    uint32_t n = 0;
    uint8_t *dst = u->dmaVirt + kBulkTxOff;
    while (u->rTail != u->rHead && n < kBulkTxMax) {
        dst[n++] = u->ring[u->rTail];
        u->rTail = (u->rTail + 1u) & (UsbConsoleState::kRingSize - 1u);
    }
    if (!n) return;
    cacheClean(dst, n);
    if (dwcStartTrb(u, kEp2In, kTrbEp2In, u->dmaPhys + kBulkTxOff, n, kTrbNormal, &u->ep2InRsc)) {
        u->ep2InBusy = true;
        u->ep2InStartMs = uptimeMs(u);
        u->txBytes += n;
        u->txPackets++;
    }
}

/* PERIDOT_F357_OSLOG_XRAY: non-reentrant flow-controlled TX helpers (called only from usbWorkerThread) */
static uint32_t usbRingFree(const UsbConsoleState *u) {
    uint32_t used = (u->rHead - u->rTail) & (UsbConsoleState::kRingSize - 1u);
    return (UsbConsoleState::kRingSize - 1u) - used;
}

static bool usbWriteFlow(UsbConsoleState *u, const char *data, size_t len) {
    if (!data || len == 0u) return true;
    size_t sent = 0;
    while (sent < len) {
        uint32_t chunk = (uint32_t)(len - sent);
        if (chunk > 8192u) chunk = 8192u;
        uint32_t waited = 0;
        while (usbRingFree(u) < chunk + 1024u) {
            pumpTx(u);
            if (u->phyAttached) pollEvents(u);
            if (!u->configured || !u->dtr) return false;
            IOSleep(1);
            if (++waited > 6000u) return false;
        }
        ringPush(u, data + sent, chunk);
        pumpTx(u);
        sent += chunk;
    }
    return true;
}

static bool usbStrFlow(UsbConsoleState *u, const char *s) {
    return s ? usbWriteFlow(u, s, strlen(s)) : true;
}

static void usbFlushFlow(UsbConsoleState *u) {
    for (uint32_t i = 0; i < 6000u; ++i) {
        pumpTx(u);
        if (u->phyAttached) pollEvents(u);
        if (!u->configured || !u->dtr) break;
        if (u->rHead == u->rTail && !u->ep2InBusy) break;
        IOSleep(1);
    }
}

static bool usbStreamFileRangeB64(UsbConsoleState *u, const char *path,
                                  uint64_t startOff, uint32_t wantLen, uint32_t totalSize) {
    static const char kB64[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char hdr[384];
    usb_snprintf(hdr, sizeof(hdr),
                 "--- OSLOG_FILE_BEGIN path=%s off=%llu len=%u total=%u ---\r\n",
                 path, (unsigned long long)startOff, wantLen, totalSize);
    if (!usbStrFlow(u, hdr)) return false;

    uint8_t *raw = reinterpret_cast<uint8_t *>(IOMallocData(3072u));
    char *b64 = reinterpret_cast<char *>(IOMallocData(4400u));
    if (!raw || !b64) {
        if (raw) IOFreeData(raw, 3072u);
        if (b64) IOFreeData(b64, 4400u);
        return false;
    }

    uint64_t off = startOff;
    uint32_t rem = wantLen;
    bool ok = true;
    while (rem > 0u) {
        uint32_t toRead = (rem < 3072u) ? rem : 3072u;
        uint32_t got = 0u;
        int err = peridot_oslog_read_chunk(path, off, raw, toRead, &got);
        if (err != 0 || got == 0u) break;
        uint32_t outp = 0u;
        uint32_t col = 0u;
        for (uint32_t i = 0; i < got; i += 3u) {
            uint32_t a = raw[i];
            uint32_t b = (i + 1u < got) ? raw[i + 1u] : 0u;
            uint32_t c = (i + 2u < got) ? raw[i + 2u] : 0u;
            uint32_t v = (a << 16) | (b << 8) | c;
            b64[outp++] = kB64[(v >> 18) & 0x3Fu];
            b64[outp++] = kB64[(v >> 12) & 0x3Fu];
            b64[outp++] = (i + 1u < got) ? kB64[(v >> 6) & 0x3Fu] : '=';
            b64[outp++] = (i + 2u < got) ? kB64[v & 0x3Fu] : '=';
            col += 4u;
            if (col >= 76u) {
                b64[outp++] = '\r';
                b64[outp++] = '\n';
                col = 0u;
            }
        }
        if (col > 0u) {
            b64[outp++] = '\r';
            b64[outp++] = '\n';
        }
        if (!usbWriteFlow(u, b64, outp)) { ok = false; break; }
        off += got;
        rem -= got;
        if (got < toRead) break;
    }

    IOFreeData(raw, 3072u);
    IOFreeData(b64, 4400u);
    if (ok) ok = usbStrFlow(u, "--- OSLOG_FILE_END ---\r\n");
    return ok;
}

static void runOslogDump(UsbConsoleState *u, uint32_t mode) {
    if (!peridot_oslog_list_files || !peridot_oslog_read_chunk) {
        usbStrFlow(u, "\r\n[OSLOG-f357] helpers not linked\r\n");
        return;
    }
    char *listBuf = reinterpret_cast<char *>(IOMallocData(16384u));
    if (!listBuf) return;
    char bestPaths[5][256];
    uint32_t bestSizes[5];
    bzero(bestPaths, sizeof(bestPaths));
    bzero(bestSizes, sizeof(bestSizes));
    uint32_t llen = peridot_oslog_list_files(listBuf, 16384u, bestPaths, bestSizes);
    if (llen > 0u) usbWriteFlow(u, listBuf, llen);
    IOFreeData(listBuf, 16384u);

    if (mode == 1u) {
        /* Budgets: [0]=Persist_latest (1536K/1024K), [1]=Persist_prev (512K),
         *          [2]=Special_latest (512K), [3]=Signpost_latest (256K), [4]=timesync (64K) */
        const uint32_t fullCap[5] = { 1572864u, 524288u, 524288u, 262144u, 65536u };
        const uint32_t tailCap[5] = { 1048576u, 524288u, 393216u, 196608u, 65536u };
        for (unsigned i = 0; i < 5u; ++i) {
            if (!bestPaths[i][0] || bestSizes[i] == 0u) continue;
            uint32_t sz = bestSizes[i];
            if (sz <= fullCap[i]) {
                if (!usbStreamFileRangeB64(u, bestPaths[i], 0u, sz, sz)) break;
            } else {
                /* Send file header (first 4096 B) + tail window for independent tracev3 chunk decoding */
                if (!usbStreamFileRangeB64(u, bestPaths[i], 0u, 4096u, sz)) break;
                uint32_t tlen = tailCap[i];
                uint64_t toff = (uint64_t)(sz - tlen);
                if (!usbStreamFileRangeB64(u, bestPaths[i], toff, tlen, sz)) break;
            }
        }
    } else if (mode == 3u) {
        /* F435: Boot-head os_log dump from off=0 to capture CommCenter startup & Preferences hang */
        const unsigned idxs[2] = { 0u, 2u }; /* [0]=Persist_latest, [2]=Special_latest */
        const uint32_t headCap[2] = { 12582912u, 2097152u }; /* 12 MiB + 2 MiB */
        for (unsigned k = 0u; k < 2u; ++k) {
            unsigned i = idxs[k];
            if (!bestPaths[i][0] || bestSizes[i] == 0u) continue;
            uint32_t sz = bestSizes[i];
            uint32_t want = (sz < headCap[k]) ? sz : headCap[k];
            if (!usbStreamFileRangeB64(u, bestPaths[i], 0u, want, sz)) break;
        }
    }
    usbStrFlow(u, "=== END_OSLOG_DUMP-f357 ===\r\n");
    usbFlushFlow(u);
}

static bool initDwc3Device(UsbConsoleState *u, bool phySoftReset = false, bool isReattach = false) {
    /* 1. Stop any active transfer & pulse VBUS low for clean host detach */
    uint32_t dctl = r32(u->dwc, kDctl);
    if (dctl & (1u << 31)) {
        w32(u->dwc, kDctl, dctl & ~(1u << 31));
        for (uint32_t i = 0; i < 25000u; ++i) {
            if (r32(u->dwc, kDsts) & (1u << 22)) break;
            IODelay(2);
        }
    }
    if (u->qs) {
        if (!u->haveOrigRegs) {
            u->origGenCfg = r32(u->qs, kQsGeneralCfg);
            u->origHsPhy  = r32(u->qs, kQsHsPhyCtrl);
            u->haveOrigRegs = true;
        }
        /* Force software VBUS invalid briefly so host sees a crisp disconnect */
        w32(u->qs, kQsHsPhyCtrl, (u->origHsPhy | kHsPhySwSess) & ~kHsPhyVbusVld);
        IOSleep(phySoftReset ? 180 : (isReattach ? 120 : 50));
    }
    if (phySoftReset) {
        /* Standard Synopsys DWC3 GUSB2PHYCFG0.PHYSOFTRST (bit 31); never touch SM8350 QUSB2 regs on SM8635 eUSB2! */
        uint32_t p2 = r32(u->dwc, kGusb2phycfg0);
        usbLinkSay(u, "PHYSOFTRST pulse before=%08x", p2);
        w32(u->dwc, kGusb2phycfg0, p2 | (1u << 31));
        IOSleep(10);
        w32(u->dwc, kGusb2phycfg0, p2 & ~(1u << 31));
        IOSleep(10);
        usbLinkSay(u, "PHYSOFTRST pulse after=%08x", r32(u->dwc, kGusb2phycfg0));
    }

    /* 2. Device-only soft reset (preserves bootloader PHY & clocks!) */
    w32(u->dwc, kDctl, (1u << 30));
    bool rstDone = false;
    for (uint32_t i = 0; i < 25000u; ++i) {
        if (!(r32(u->dwc, kDctl) & (1u << 30))) { rstDone = true; break; }
        IODelay(2);
    }
    if (!rstDone) { u->lastErr = 0x2001u; return false; }

    /* 3. Disable USB2 PHY suspend AFTER CSFTRST (peridot.dtb: snps,dis_u2_susphy_quirk) */
    uint32_t phy2 = r32(u->dwc, kGusb2phycfg0);
    w32(u->dwc, kGusb2phycfg0, phy2 & ~(1u << 6));

    /* Ensure device mode in GCTL bits [13:12] = 2 (PRTCAPDIR=Device) and DSBLCLKGTNG bit 0 = 1 */
    uint32_t gctl = r32(u->dwc, kGctl);
    gctl = (gctl & ~(3u << 12)) | (2u << 12) | (1u << 0);
    w32(u->dwc, kGctl, gctl);
    u->stage = 3;

    /* 4. Configure Event Buffer 0 (polled -> INTMASK bit 31 = 1) */
    uint64_t evPhys = u->dmaPhys + kEvtBufOff;
    w32(u->dwc, kGevntAdrLo0, static_cast<uint32_t>(evPhys & 0xffffffffULL));
    w32(u->dwc, kGevntAdrHi0, static_cast<uint32_t>(evPhys >> 32));
    w32(u->dwc, kGevntSiz0, kEvtBufSize | (1u << 31));
    uint32_t stale = r32(u->dwc, kGevntCnt0) & 0xfffcu;
    if (stale) w32(u->dwc, kGevntCnt0, stale);
    u->evtHead = 0;

    /* 5. Configure DCFG: High-Speed (0), addr=0, NUMP=4, LPMCAP=0 */
    uint32_t dcfg = r32(u->dwc, kDcfg);
    dcfg &= ~((7u << 0) | (0x7fu << 3) | (0x1fu << 17) | (1u << 22));
    dcfg |= (0u << 0) | (4u << 17);
    w32(u->dwc, kDcfg, dcfg);

    /* 6. Enable Device Events: Disconnect(0), Reset(1), ConnectDone(2), LinkState(3) */
    w32(u->dwc, kDevten, 0x0fu);

    /* 7. Initialize EP0 OUT (phys 0) & EP0 IN (phys 1) */
    if (!dwcEpCmd(u, kEp0Out, kCmdDepStartCfg, 0, 0, 0)) return false;
    uint32_t p0_ep0 = (0u << 1) | (64u << 3);
    uint32_t p1_ep0o = (1u << 8) | (1u << 10) | (kEp0Out << 25);
    uint32_t p1_ep0i = (1u << 8) | (1u << 10) | (kEp0In << 25);
    if (!dwcEpCmd(u, kEp0Out, kCmdDepCfg, p0_ep0, p1_ep0o, 0)) return false;
    if (!dwcEpCmd(u, kEp0In,  kCmdDepCfg, p0_ep0, p1_ep0i, 0)) return false;
    if (!dwcEpCmd(u, kEp0Out, kCmdDepXferCfg, 1u, 0, 0)) return false;
    if (!dwcEpCmd(u, kEp0In,  kCmdDepXferCfg, 1u, 0, 0)) return false;
    w32(u->dwc, kDalepena, (1u << kEp0Out) | (1u << kEp0In));

    ep0ArmSetup(u);

    /* 8. Assert QSCRATCH SW_SESSVLD_SEL | UTMI_OTG_VBUS_VALID, then RUN_STOP = 1! */
    if (u->qs) {
        w32(u->qs, kQsHsPhyCtrl, u->origHsPhy | kHsPhySwSess | kHsPhyVbusVld);
        /* Keep SS PHY lane0 power-present clear since peridot runs HS-only */
        uint32_t ss = r32(u->qs, kQsSsPhyCtrl);
        w32(u->qs, kQsSsPhyCtrl, ss & ~(1u << 24));
        IODelay(2000);
    }
    w32(u->dwc, kDctl, r32(u->dwc, kDctl) | (1u << 31));
    u->stage = 4;
    u->phyAttached = true;
    if (&peridot_battery_kick_refresh) peridot_battery_kick_refresh();
    u->attachStartSec = uptimeSec(u);
    if (u->firstAttachMs == 0ULL) u->firstAttachMs = uptimeMs(u);
    u->attachCount++;
    if (&native_usb_phy_stats) {
        native_usb_phy_stats[0] = 1;
        native_usb_phy_stats[1] = static_cast<int32_t>(u->detachCount);
        native_usb_phy_stats[2] = static_cast<int32_t>(u->attachCount);
    }
    return true;
}

static uint64_t elapsedMsSince(uint64_t startAbs) {
    uint64_t now = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now > startAbs ? (now - startAbs) : 0, &ns);
    return ns / 1000000ULL;
}

static bool isWallOnlyCharger(int32_t adap, int32_t real) {
    auto wall = [](int32_t t) -> bool {
        return t == 2 /* DCP */ || t == 4 /* ACA */ || t == 6 /* PD */ ||
               t == 8 /* PD_PPS */ || t == 9 /* BrickID */ ||
               (t >= 0x80 && t <= 0x82) || t == 0x84; /* HVDCP / QC2 / QC3 / QC3.5 */
    };
    if (adap == 7 || real == 7) return false; /* PD_DRP can carry PC USB data */
    return wall(real) || wall(adap);
}

static bool isDataCapableCharger(int32_t adap, int32_t real) {
    return adap == 1 /* SDP */ || adap == 3 /* CDP */ || adap == 7 /* PD_DRP */ ||
           real == 1 || real == 3 || real == 7;
}

static void usbDetachPhy(UsbConsoleState *u) {
    if (!u || !u->phyAttached) return;
    configureDataEndpoints(u, false);
    u->bannerSent = false;
    u->ep0OutBusy = false; u->ep0OutRsc = 0;
    u->ep0InBusy  = false; u->ep0InRsc  = 0;
    uint32_t dctl = r32(u->dwc, kDctl);
    if (dctl & (1u << 31)) {
        w32(u->dwc, kDctl, dctl & ~(1u << 31));
        for (uint32_t i = 0; i < 25000u; ++i) {
            if (r32(u->dwc, kDsts) & (1u << 22)) break;
            IODelay(2);
        }
    }
    if (u->qs) {
        /* Explicitly clear SW_SESSVLD_SEL | UTMI_OTG_VBUS_VALID so USB2 PHY releases D+/D- Hi-Z
         * for clean PM8550B BC1.2/HVDCP/Xiaomi fast-charge negotiation! */
        w32(u->qs, kQsHsPhyCtrl, u->origHsPhy & ~(kHsPhySwSess | kHsPhyVbusVld));
    }
    u->phyAttached = false;
    if (&peridot_battery_kick_refresh) peridot_battery_kick_refresh();
    u->detachCount++;
    u->stage = 6; /* detached for clean charging */
    if (&native_usb_phy_stats) {
        native_usb_phy_stats[0] = 0;
        native_usb_phy_stats[1] = static_cast<int32_t>(u->detachCount);
        native_usb_phy_stats[2] = static_cast<int32_t>(u->attachCount);
    }
}

static void usbCheckChargerCoex(UsbConsoleState *u) {
    if (!u || u->usbAlways) return;
    uint32_t seq = __atomic_load_n(&gChgSeq, __ATOMIC_ACQUIRE);
    int32_t online = __atomic_load_n(&gChgOnline, __ATOMIC_RELAXED);
    int32_t adap   = __atomic_load_n(&gChgAdapType, __ATOMIC_RELAXED);
    int32_t real   = __atomic_load_n(&gChgRealType, __ATOMIC_RELAXED);

    if (seq != 0u && online != u->lastChgOnline) {
        u->lastChgOnline = online;
        if (online == 1) {
            u->plugInAbs = mach_absolute_time();
            u->offlineSinceAbs = 0;
            u->triedThisPlug = u->phyAttached;
        } else {
            u->offlineSinceAbs = mach_absolute_time();
            u->triedThisPlug = false;
        }
    }

    if (u->phyAttached) {
        if (u->configured) {
            /* Connected to a real PC USB host: only detach if VBUS genuinely gone for >=1s */
            if (seq != 0u && online == 0 && u->offlineSinceAbs != 0 && elapsedMsSince(u->offlineSinceAbs) >= 1000ULL) {
                usbDetachPhy(u);
            }
            return;
        }
        /* Not enumerated by any PC host */
        if (seq != 0u && online == 0) {
            usbDetachPhy(u);
            return;
        }
        if (seq != 0u && online == 1 && isWallOnlyCharger(adap, real)) {
            usbDetachPhy(u);
            return;
        }
        /* No USB Reset from any PC host within 4s of attach -> release D+ pull-up for wall chargers */
        uint32_t nowS = uptimeSec(u);
        if (u->rstCount == 0u && nowS >= u->attachStartSec + 4u) {
            usbDetachPhy(u);
            if (seq != 0u && online == 1 && (adap == 1 || adap == 0x83 || adap == 0)) {
                __atomic_store_n(&gApsdRerunHint, 1u, __ATOMIC_RELEASE);
            }
            return;
        }
    } else {
        /* PHY detached: auto-reattach ONLY when a PC data port is plugged in and APSD has settled (>=450ms) */
        if (seq != 0u && online == 1 && !u->triedThisPlug && isDataCapableCharger(adap, real)) {
            if (u->plugInAbs != 0 && elapsedMsSince(u->plugInAbs) >= 450ULL) {
                u->triedThisPlug = true;
                u->rstCount = 0;
                initDwc3Device(u);
            }
        }
    }
}


static bool dwc3SoftReattach(UsbConsoleState *u, bool phySoftReset, const char *reason) {
    if (!u || !u->dwc || !u->dmaVirt) return false;
    usbLinkSay(u, "reattach(%s) phy=%u reason=%s", phySoftReset ? "dwc3+phy" : "dwc3",
               phySoftReset ? 1u : 0u, reason ? reason : "-");
    usbLinkSnapshot(u, "before");
    configureDataEndpoints(u, false);
    u->bannerSent = false;
    u->ep0OutBusy = false; u->ep0OutRsc = 0;
    u->ep0InBusy  = false; u->ep0InRsc  = 0;
    u->ep2InStartMs = 0ULL;
    u->rstCount = 0u;
    if (phySoftReset) u->phyResetCount++;
    u->reattachCount++;
    bool ok = initDwc3Device(u, phySoftReset, true);
    usbLinkSay(u, "reattach %s (re=%u phy=%u)", ok ? "ok" : "FAILED", u->reattachCount, u->phyResetCount);
    usbLinkSnapshot(u, "after");
    usbLinkLogFlush(u, true);
    return ok;
}

static void usbLinkHealthCheck(UsbConsoleState *u) {
    if (!u || !u->phyAttached || !u->dwc) return;
    uint64_t nowMs = uptimeMs(u);
    if (nowMs < u->lastLinkCheckMs + 100ULL) return;
    u->lastLinkCheckMs = nowMs;

    uint32_t chgSeq = __atomic_load_n(&gChgSeq, __ATOMIC_ACQUIRE);
    int32_t online = __atomic_load_n(&gChgOnline, __ATOMIC_RELAXED);
    if (!u->usbAlways && chgSeq != 0u && online == 0) {
        return; /* Cable genuinely unplugged */
    }

    bool alive = dwc3LinkAliveSample(u);
    bool txStalled = (u->configured != 0u && u->dtr != 0u && u->ep2InBusy &&
                      u->ep2InStartMs != 0ULL && (nowMs - u->ep2InStartMs) >= 4000ULL);
    if (alive && !txStalled) {
        if (!u->linkUp && u->linkLostAtMs != 0ULL) {
            usbLinkSay(u, "LINK BACK after %llu ms and %u tries",
                       (unsigned long long)(nowMs - u->linkLostAtMs), u->linkTries);
            usbLinkSnapshot(u, "back");
            u->reconnPending = true;
            usbLinkLogFlush(u, true);
        } else if (!u->linkEverUp) {
            usbLinkSnapshot(u, "first-on");
        }
        u->linkUp = true;
        u->linkEverUp = true;
        u->linkLostAtMs = 0ULL;
        u->linkTries = 0u;
        u->linkNextTryMs = 0ULL;
        return;
    }

    if (txStalled) {
        u->txStallCount++;
        u->linkLosses++;
        u->linkUp = false;
        u->linkLostAtMs = nowMs;
        u->linkTries++;
        usbLinkSay(u, "TX stall >4000ms (loss=%u txst=%u)", u->linkLosses, u->txStallCount);
        dwc3SoftReattach(u, false, "tx-stall");
        u->linkNextTryMs = nowMs + 4000ULL;
        return;
    }

    if (u->linkUp) {
        u->linkUp = false;
        u->linkLostAtMs = nowMs;
        u->linkNextTryMs = nowMs + 1500ULL;
        u->linkLosses++;
        usbLinkSay(u, "link lost (loss=%u)", u->linkLosses);
        usbLinkSnapshot(u, "lost");
        usbLinkLogFlush(u, false);
        return;
    }

    bool shouldRecover = u->linkEverUp || u->usbAlways || (chgSeq != 0u && online == 1);
    if (shouldRecover) {
        if (u->linkLostAtMs == 0ULL) {
            if (u->firstAttachMs != 0ULL && nowMs >= u->firstAttachMs + 8000ULL) {
                u->linkLostAtMs = nowMs;
                u->linkNextTryMs = nowMs;
            }
        }
        if (u->linkLostAtMs != 0ULL && nowMs >= u->linkNextTryMs) {
            u->linkTries++;
            bool doPhy = (u->linkTries >= 3u && (u->linkTries % 2u) == 0u);
            dwc3SoftReattach(u, doPhy, u->linkEverUp ? "lost-recover" : "boot-wait");
            u->linkNextTryMs = nowMs + (u->linkTries < 6u ? 4000ULL : 15000ULL);
        }
    }
}

/* PERIDOT_F527_USB_ENUM_WALL_LATCH: keep 2 ms EP0 polling throughout the <=6s host enumeration
 * window after PHY attach or USB Reset (even when dispOff==1!) and whenever an EP0 control stage
 * is in flight, preventing Windows xHCI 500 ms GET_DESCRIPTOR timeouts on screen-off plug-in
 * while preserving 200 ms standby sleep whenever PHY is detached or idle after enumeration. */
static inline uint32_t computeUsbPollSleepMs527(bool liveConnected, bool txPending,
                                                bool dispOff, bool phyAttached,
                                                uint32_t ep0Phase, uint32_t nowS,
                                                uint32_t attachStartSec, uint32_t lastIoSec) {
    if (liveConnected) {
        if (txPending || nowS <= lastIoSec + 1u) return 2u;
        return dispOff ? 100u : 15u;
    }
    if (phyAttached && (ep0Phase != kEp0Setup || nowS <= attachStartSec + 6u)) {
        return 2u;
    }
    return dispOff ? 200u : 50u;
}
/* END_PERIDOT_F527_USB_HELPER */

static void usbWorkerThread(void *arg, wait_result_t) {
    UsbConsoleState *u = static_cast<UsbConsoleState *>(arg);
    if (!u) return;
    thread_set_thread_name(current_thread(), "peridot-usb-console");
    u->bootAbs = mach_absolute_time();

    /* Map DWC3, QSCRATCH & APPS SMMU */
    IODeviceMemory *m1 = IODeviceMemory::withRange(kDwc3Phys, kDwc3Bytes);
    if (m1) { u->dwcMap = m1->map(kIOMapAnywhere | kIOMapInhibitCache); m1->release(); }
    constexpr uint64_t kQscratchPagePhys = kQscratchPhys & ~0x3fffULL;
    constexpr uint64_t kQscratchPageOff  = kQscratchPhys & 0x3fffULL;
    IODeviceMemory *m1b = IODeviceMemory::withRange(kQscratchPagePhys, 0x4000ULL);
    if (m1b) { u->qsMap = m1b->map(kIOMapAnywhere | kIOMapInhibitCache); m1b->release(); }
    IODeviceMemory *m2 = IODeviceMemory::withRange(kSmmuPhys, kSmmuBytes);
    if (m2) { u->smmuMap = m2->map(kIOMapAnywhere | kIOMapInhibitCache); m2->release(); }
    if (!u->dwcMap || !u->smmuMap) {
        u->stage = 9; u->lastErr = 0x0001u;
        updateHudLine(u);
        return;
    }
    u->dwc = reinterpret_cast<volatile uint8_t *>(u->dwcMap->getVirtualAddress());
    if (u->qsMap) u->qs = reinterpret_cast<volatile uint8_t *>(u->qsMap->getVirtualAddress()) + kQscratchPageOff;
    u->smmu = reinterpret_cast<volatile uint8_t *>(u->smmuMap->getVirtualAddress());
    u->stage = 1;

    u->snpsid = r32(u->dwc, kGsnpsid);
    u->initDsts = r32(u->dwc, kDsts);
    u->speed = u->initDsts & 7u;
    uint32_t hi = (u->snpsid >> 16) & 0xffffu;
    printf("peridot-usb: mode=%u GSNPSID=0x%08x DSTS=0x%08x GCTL=0x%08x\n",
           u->mode, u->snpsid, u->initDsts, r32(u->dwc, kGctl));

    if (hi != 0x5533u && hi != 0x3331u) {
        u->stage = 9; u->lastErr = 0x0002u;
        updateHudLine(u);
        return;
    }

    bool smmuOk = setupUsbSmmu(u, u->mode >= 2u);
    printf("peridot-usb: SMMU SID=0x%x state=%u slot=%u bank=%u SMR=0x%08x S2CR=0x%08x\n",
           kUsbSmmuSid, u->smmuState, u->smmuSlot, u->smmuBank, u->smmuSmr, u->smmuS2cr);
    u->stage = 2;
    updateHudLine(u);

    if (u->mode == 1u || !smmuOk) {
        /* Read-only probe or SMMU not available: keep HUD L8 updated cleanly */
        for (;;) {
            updateHudLine(u);
            IOSleep(1000);
        }
    }

    /* Allocate 64 KiB physically contiguous DMA buffer */
    u->dmaDesc = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone),
        kDmaSize, 4096);
    if (!u->dmaDesc) {
        u->stage = 9; u->lastErr = 0x0003u;
        updateHudLine(u);
        return;
    }
    u->dmaVirt = static_cast<uint8_t *>(u->dmaDesc->getBytesNoCopy());
    IOByteCount contig = 0;
    u->dmaPhys = u->dmaDesc->getPhysicalSegment(0, &contig, kIOMemoryMapperNone);
    if (!u->dmaVirt || !u->dmaPhys || contig < kDmaSize) {
        u->stage = 9; u->lastErr = 0x0004u;
        updateHudLine(u);
        return;
    }
    bzero(u->dmaVirt, kDmaSize);
    cacheClean(u->dmaVirt, kDmaSize);

    if (!initDwc3Device(u)) {
        printf("peridot-usb: initDwc3Device failed err=0x%x\n", u->lastErr);
        u->stage = 9;
        updateHudLine(u);
        return;
    }
    printf("peridot-usb: DWC3 HS CDC-ACM active (dma=0x%llx)\n", (unsigned long long)u->dmaPhys);
    updateHudLine(u);

    uint32_t always = 0u;
    if (PE_parse_boot_argn("peridot-usb-always", &always, sizeof(always)) && always != 0u) {
        u->usbAlways = true;
    }
    runProbe16k(true);

    for (;;) {
        usbCheckChargerCoex(u);
        if (u->phyAttached) {
            pollEvents(u);
            usbLinkHealthCheck(u);
        }

        /* Always latch early kernel log from boot second 0 (even before host opens COMx) */
        bool liveConnected = (u->configured != 0u && u->dtr != 0u);
        if (liveConnected && !u->bannerSent) {
            drainMsgBuf(u, false, true, false);
            if (!u->initialBannerSent) {
                char hdr[256];
                usb_snprintf(hdr, sizeof(hdr),
                             "\r\n=== Peridot SM8635 XNU USB Console stage2-r15 (GSNPSID=0x%08x SMMU=%u(%u/%u) spd=%u early=%uB) ===\r\n"
                             "Commands: [s]=status [e]=early [m]=dmesg [U]=usblink [u]=reattach [y]=phyreset [!]=fastboot [h]=help\r\n",
                             u->snpsid, u->smmuState, u->smmuSlot, u->smmuBank, u->speed, u->earlyLen);
                ringStr(u, hdr);
                emitStatusSnapshot(u, "INIT");
                emitProbe16kFull(u);
                if (u->earlyLen > 0u) {
                    ringStr(u, "--- EARLY BOOT LOG (filtered) ---\r\n");
                    ringPush(u, u->earlyLog, u->earlyLen);
                    ringStr(u, "--- LIVE STREAM ---\r\n");
                }
                u->initialBannerSent = true;
            } else {
                char rhdr[192];
                usb_snprintf(rhdr, sizeof(rhdr),
                             "\r\n=== [USB-LINK] RECONNECTED (losses=%u re=%u phy=%u txst=%u) ===\r\n",
                             u->linkLosses, u->reattachCount, u->phyResetCount, u->txStallCount);
                ringStr(u, rhdr);
                emitStatusSnapshot(u, "RECONN");
                u->reconnPending = false;
            }
            u->bannerSent = true;
        } else {
            drainMsgBuf(u, false, true, liveConnected);
        }

        if (liveConnected) {
            uint32_t nowS = uptimeSec(u);
            if (nowS >= u->lastHbSec + 5u) {
                u->lastHbSec = nowS;
                emitStatusSnapshot(u, "HB");
            }
            if (u->diagDumpReq != 0u) {
                uint32_t req = u->diagDumpReq;
                u->diagDumpReq = 0u;
                runOslogDump(u, req);
            }
            stage2Tick(u);
            if (!stage2QueueBinaryPacket(u)) pumpTx(u);
        }

        if (u->manualReattachReq != 0u) {
            if (u->manualReattachDelay > 0u && liveConnected && (u->rHead != u->rTail || u->ep2InBusy)) {
                u->manualReattachDelay--;
                pumpTx(u);
            } else {
                uint32_t mreq = u->manualReattachReq;
                u->manualReattachReq = 0u;
                IOSleep(80);
                u->linkLostAtMs = uptimeMs(u);
                u->linkUp = false;
                u->linkLosses++;
                u->linkTries = 1u;
                dwc3SoftReattach(u, mreq == 2u, mreq == 2u ? "manual-phy" : "manual-soft");
                u->linkNextTryMs = uptimeMs(u) + 4000ULL;
            }
        }
        if (__atomic_exchange_n(&gUsbRebootFastbootReq, 0u, __ATOMIC_ACQ_REL) && &boot_reset_bootloader) {
            usbLinkSay(u, "reboot fastboot requested via [!]");
            usbLinkLogFlush(u, true);
            if (liveConnected) { pumpTx(u); }
            char msg[128] = {};
            IOSleep(200);
            int rc = boot_reset_bootloader(msg, sizeof(msg));
            char rbuf[192];
            usb_snprintf(rbuf, sizeof(rbuf), "[RESET] returned rc=%d: %s\r\n", rc, msg);
            ringStr(u, rbuf);
        }
        usbLinkLogFlush(u, false);

        uint32_t nowS = uptimeSec(u);
        Probe16kState *p16st = __atomic_load_n(&gProbe16k, __ATOMIC_ACQUIRE);
        if (p16st && p16st->scanCount == 1u &&
            probe16kSeenCount() < probe16kClampN(p16st->maxCpu ? p16st->maxCpu : 8u) &&
            nowS >= 3u) {
            runProbe16k(true);
        }
        if (nowS != u->lastHudSec) {
            u->lastHudSec = nowS;
            updateHudLine(u);
        }
        const bool dispOff = (&peridot_display_off) && (__atomic_load_n(&peridot_display_off, __ATOMIC_ACQUIRE) != 0u);
        const bool txPending = (u->rHead != u->rTail) || u->ep2InBusy || u->scrActive || u->scrReq || u->pflActive || u->scrCtrlPending;
        if (txPending) u->lastIoSec = nowS;
        uint32_t usbSleepMs = computeUsbPollSleepMs527(
            liveConnected, txPending, dispOff, u->phyAttached,
            u->ep0Phase, nowS, u->attachStartSec, u->lastIoSec);
        native_usb_poll_ms = usbSleepMs;
        IOSleep(usbSleepMs);
    }
}

} /* namespace */

extern "C" void peridot_usb_notify_charger(int32_t usb_online, int32_t adap_type, int32_t real_type) {
    __atomic_store_n(&gChgOnline, usb_online, __ATOMIC_RELAXED);
    __atomic_store_n(&gChgAdapType, adap_type, __ATOMIC_RELAXED);
    __atomic_store_n(&gChgRealType, real_type, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gChgSeq, 1u, __ATOMIC_RELEASE);
}

extern "C" uint32_t peridot_usb_take_apsd_rerun_hint(void) {
    return __atomic_exchange_n(&gApsdRerunHint, 0u, __ATOMIC_ACQ_REL);
}

extern "C" void peridot_usb_probe(void) {
    if (__atomic_exchange_n(&gUsbStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    uint32_t mode = 0;
    if (!PE_parse_boot_argn("peridot-usb", &mode, sizeof(mode)) || mode == 0u || mode >= 4u) return;
    gUsb = static_cast<UsbConsoleState *>(IOMallocZero(sizeof(UsbConsoleState)));
    if (!gUsb) return;
    gUsb->mode = mode;
    gUsb->scrMaxH = UsbConsoleState::kScrMaxH;
    gUsb->scrMaxFps = 1u;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(usbWorkerThread, gUsb, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
