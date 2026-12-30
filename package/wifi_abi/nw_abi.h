/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Offline compile-time compatibility header for Ath12kWifi / libPeridotAth11k nw_abi.h.
 *
 * NOTE: UniXNU/Ath12kWifi is not vendored in this workspace (only referenced in
 * UniXNU/components.toml at rev aa9a1b024ffb5ca782fda6a4f43c23e32f5383af, and
 * CM pins rev f6bf561f92cc42761bdd417fce1d53fe1db9477c with a custom WCN6750
 * ath11k_ahb build libPeridotAth11k.a).
 *
 * build-peridot-peripherals.py places this directory LAST on the include path
 * (after any real Ath12kWifi/include directory), so when mainline supplies the
 * pinned Ath12kWifi headers they take precedence with zero conflicts.
 */
#ifndef NW_ABI_H
#define NW_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NW_WIFI_SCAN_FREQUENCIES_MAX 32u

enum nw_sta_state {
    NW_STA_OFF      = 0,
    NW_STA_IDLE     = 1,
    NW_STA_SCANNING = 2,
    NW_STA_AUTH     = 3,
    NW_STA_ASSOC    = 4,
    NW_STA_KEYS     = 5,
    NW_STA_UP       = 6,
};

enum nw_connect_result {
    NW_RES_OK       = 0,
    NW_RES_FAILED   = 1,
    NW_RES_BAD_KEY  = 2,
    NW_RES_TIMEOUT  = 3,
};

struct lx_platform {
    uint64_t (*now_ms)(void);
    void (*sleep_ms)(unsigned int ms);
    void (*poll)(void);
    void (*log)(int level, const char *line);
    void (*halt)(void);
    void *(*alloc)(size_t n);
    void (*free)(void *p);
    void *(*dma_alloc)(size_t n, uint64_t *bus);
    void (*dma_free)(size_t n, void *p, uint64_t bus);
    uint64_t (*dma_map)(void *p, size_t n, int dir);
    void (*dma_sync)(uint64_t bus, size_t n, int dir);
    int (*fw_get)(const char *name, const uint8_t **data, size_t *size);
    uint64_t (*now_ns)(void);
    uint64_t (*boottime_ns)(void);
    void (*busy_delay_us)(unsigned int us);
    void (*preempt_disable)(void);
    void (*preempt_enable)(void);
};

struct nw_board {
    void *bar;
    size_t bar_len;
    uint16_t device_id;
    uint16_t msi_cap;
    int irq_base;
    int (*cfg_read)(void *ctx, uint32_t off, uint32_t *val);
    int (*cfg_write)(void *ctx, uint32_t off, uint32_t val);
    void *msi_target;
    void *(*map_phys)(uint64_t pa, size_t n);
    uint32_t diagnostics;
};

struct nw_wifi_status {
    uint32_t state;
    uint32_t channels;
    uint32_t freq_mhz;
    int32_t  signal_dbm;
    uint32_t tx_rate_100kbps;
    uint8_t  mac[6];
    uint8_t  bssid[6];
    uint8_t  ssid_len;
    uint8_t  ssid[32];
};

struct nw_bss_info {
    uint8_t  bssid[6];
    uint8_t  ssid_len;
    uint8_t  ssid[32];
    uint32_t freq_mhz;
    int32_t  signal_dbm;
    uint16_t beacon_int;
    uint16_t caps;
    uint32_t age_ms;
    uint16_t ie_len;
    uint8_t  ie[1024];
};

struct nw_buffer_stats {
    uint64_t live_dma;
    uint64_t peak_dma;
    uint64_t dma_allocations;
    uint64_t allocation_failures;
    uint64_t clones;
    uint64_t cow;
    uint64_t expansions;
    uint64_t copied_bytes;
    uint64_t pool_hits;
    uint64_t pool_misses;
    uint64_t pool_cached_bytes;
    uint64_t pool_cached_blocks;
};

typedef int (*nw_packet_reader)(void *context, size_t offset, void *destination, size_t length);

struct nw_wifi_events {
    void (*on_scan_done)(void);
    void (*on_connect_done)(int result);
    void (*on_link_lost)(int reason);
    void (*on_rx)(const uint8_t *eth, size_t length);
    void (*flush_rx)(void);
    void (*on_rx_packet)(void *context, size_t length, nw_packet_reader reader);
    void (*on_link_update)(const struct nw_wifi_status *status);
};

int nw_wifi_start(const struct lx_platform *plat, const struct nw_board *board);
int nw_wifi_step(void);
void nw_wifi_stop(void);
void nw_wifi_set_events(const struct nw_wifi_events *events);
void nw_wifi_status_get(struct nw_wifi_status *out);
void nw_wifi_link_state(char *buf, size_t cap);
void nw_wifi_tx_reasons(char *buf, size_t cap);
void nw_wifi_buffer_stats_get(struct nw_buffer_stats *out);
int nw_wifi_bss_count(void);
int nw_wifi_bss_get(int index, struct nw_bss_info *out);
int nw_wifi_scan(const uint8_t *ssid, uint32_t ssid_len);
int nw_wifi_scan_frequencies(const uint8_t *ssid, uint32_t ssid_len,
                             const uint32_t *freqs_mhz, uint32_t freq_count);
int nw_wifi_connect(const uint8_t *ssid, uint32_t ssid_len,
                    const uint8_t *bssid, const char *key, uint32_t key_len);
int nw_wifi_disconnect(void);
int nw_wifi_power(int on);
int nw_wifi_set_powersave(int enable, int timeout_ms);
int nw_wifi_tx_packet(void *context, size_t length, nw_packet_reader reader,
                      void (*release)(void *context));
void nw_wifi_irq_mode(int hw_irq);
void nw_wifi_irq_pending(uint32_t vec_mask);
unsigned nw_wifi_wait_ms(unsigned max_ms);

#ifdef __cplusplus
}
#endif

#endif /* NW_ABI_H */
