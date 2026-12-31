// SPDX-License-Identifier: BSD-2-Clause-Patent
// Weak-fallback definitions for the optional Ath12kWifi/WCN6750 data plane and
// ShengEthernet bridge. They keep the Batch 6 archive link-closed in builds
// where libPeridotAth11k.a is absent; with peridot-wpss=0 (the default) none of
// the Wi-Fi probe path runs, and with peridot-wpss=1 the probe logs failure and
// returns cleanly instead of hitting undefined symbols at link time.
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#include <sys/kernel_types.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#include "nw_abi.h"
#include "nw_control_endpoint.h"

extern "C" {

/* ---- Ath12kWifi / libPeridotAth11k optional data-plane stubs ---- */
__attribute__((weak)) int nw_wifi_start(const struct lx_platform *, const struct nw_board *) { return -1; }
__attribute__((weak)) void nw_wifi_set_platform(const struct lx_platform *) {}
__attribute__((weak)) int nw_wifi_step(void) { return -1; }
__attribute__((weak)) void nw_wifi_stop(void) {}
__attribute__((weak)) void nw_wifi_poll(void) {}
__attribute__((weak)) void nw_wifi_irq_mode(int) {}
__attribute__((weak)) void nw_wifi_irq_pending(uint32_t) {}
__attribute__((weak)) unsigned nw_wifi_wait_ms(unsigned) { return 0; }
__attribute__((weak)) void nw_wifi_set_events(const struct nw_wifi_events *) {}
__attribute__((weak)) void nw_wifi_status_get(struct nw_wifi_status *out) { if (out) memset(out, 0, sizeof(*out)); }
__attribute__((weak)) void nw_wifi_link_state(char *buf, int cap) { if (buf && cap > 0) { buf[0] = 'd'; if (cap > 1) buf[1] = 'o'; if (cap > 2) buf[2] = 'w'; if (cap > 3) buf[3] = 'n'; if (cap > 4) buf[4] = 0; else buf[cap - 1] = 0; } }
__attribute__((weak)) void nw_wifi_rx_state(char *buf, int cap) { if (buf && cap > 0) buf[0] = 0; }
__attribute__((weak)) void nw_wifi_ring_state(char *buf, int cap) { if (buf && cap > 0) buf[0] = 0; }
__attribute__((weak)) void nw_wifi_tx_reasons(char *buf, int cap) { if (buf && cap > 0) buf[0] = 0; }
__attribute__((weak)) void nw_wifi_buffer_stats_get(struct nw_buffer_stats *out) { if (out) memset(out, 0, sizeof(*out)); }
__attribute__((weak)) void nw_wifi_buffer_pool_configure(size_t) {}
__attribute__((weak)) void nw_wifi_buffer_pool_trim(void) {}
__attribute__((weak)) int nw_wifi_bss_count(void) { return 0; }
__attribute__((weak)) int nw_wifi_bss_get(int, struct nw_bss_info *) { return -1; }
__attribute__((weak)) int nw_wifi_scan(const uint8_t *, size_t) { return -1; }
__attribute__((weak)) int nw_wifi_scan_frequencies(const uint8_t *, size_t, const uint32_t *, size_t) { return -1; }
__attribute__((weak)) int nw_wifi_connect(const uint8_t *, size_t, const uint8_t *, const char *, size_t) { return -1; }
__attribute__((weak)) void nw_wifi_disconnect(void) {}
__attribute__((weak)) void nw_wifi_power(int) {}
__attribute__((weak)) int nw_wifi_tx(const uint8_t *, size_t) { return -1; }
__attribute__((weak)) int nw_wifi_tx_packet(void *, size_t, nw_packet_reader, void (*)(void *)) { return -1; }

__attribute__((weak)) int nw_wifi_control_transport_set(const struct nw_control_transport *) { return -1; }
__attribute__((weak)) int nw_wifi_control_bind(const struct nw_control_dispatch *) { return -1; }
__attribute__((weak)) void nw_wifi_control_shutdown(void) {}
__attribute__((weak)) int nw_wifi_control_attach(uint64_t *session_out) { if (session_out) *session_out = 0; return -1; }
__attribute__((weak)) void nw_wifi_control_detach(uint64_t) {}
__attribute__((weak)) int nw_wifi_control_receive(uint64_t, size_t, int (*)(void *, void *, size_t), void *) { return -1; }
__attribute__((weak)) void nw_wifi_control_writable(uint64_t) {}
__attribute__((weak)) int nw_wifi_control_publish(uint64_t, const void *, size_t) { return -1; }
__attribute__((weak)) void nw_wifi_control_poll(void) {}
__attribute__((weak)) int nw_wifi_control_pending(void) { return 0; }
__attribute__((weak)) void nw_wifi_control_stats_get(struct nw_control_stats *out) { if (out) memset(out, 0, sizeof(*out)); }

__attribute__((weak)) int nw_control_begin(struct nw_control_builder *, void *, size_t, unsigned, unsigned, uint32_t, uint64_t, uint64_t, int) { return -1; }
__attribute__((weak)) int nw_control_put(struct nw_control_builder *, unsigned, const void *, size_t) { return -1; }
__attribute__((weak)) int nw_control_decode(const void *, size_t, struct nw_control_view *) { return -1; }
__attribute__((weak)) const void *nw_control_get(const struct nw_control_view *, unsigned, size_t *) { return nullptr; }
__attribute__((weak)) void nw_control_clear(void *, size_t) {}
__attribute__((weak)) int nw_control_put_u32(struct nw_control_builder *, unsigned, uint32_t) { return -1; }
__attribute__((weak)) int nw_control_put_u64(struct nw_control_builder *, unsigned, uint64_t) { return -1; }
__attribute__((weak)) int nw_control_get_u32(const struct nw_control_view *, unsigned, uint32_t *) { return -1; }
__attribute__((weak)) int nw_control_get_u64(const struct nw_control_view *, unsigned, uint64_t *) { return -1; }
__attribute__((weak)) void nw_control_reply_state(struct nw_control_builder *, uint64_t, int) {}

/* native_wifi_logf / sheng_wifi_wake / sheng_wifi_file are provided by PeridotWpssProbe.cpp. */
/* ---- ShengEthernet bridge stubs (macOS SHENG_WIFI_ETHERNET builds only) ---- */
__attribute__((weak)) bool sheng_ethernet_wifi_attach(int (*)(mbuf_t), int (*)(unsigned long, void *),
                                int (*)(unsigned long, void *, void *, uint32_t)) { return false; }
__attribute__((weak)) void sheng_ethernet_wifi_link(bool) {}
__attribute__((weak)) ifnet_t sheng_ethernet_ifnet(void) { return nullptr; }
__attribute__((weak)) unsigned sheng_receive_ethernet_batch(mbuf_t) { return 0; }
__attribute__((weak)) void sheng_wifi_resume_output(void) {}

} /* extern "C" */
