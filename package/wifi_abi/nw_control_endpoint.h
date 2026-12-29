/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Offline compile-time compatibility header for Ath12kWifi / libPeridotAth11k nw_control_endpoint.h.
 *
 * NOTE: Shadowed automatically when the real Ath12kWifi/include directory is
 * supplied on the include path during mainline linking.
 */
#ifndef NW_CONTROL_ENDPOINT_H
#define NW_CONTROL_ENDPOINT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NW_CONTROL_NAME        "org.unixnu.wifi.control"
#define NW_CONTROL_GET_SESSION 1

enum nw_control_status {
    NW_CONTROL_OK          = 0,
    NW_CONTROL_INVALID     = 1,
    NW_CONTROL_BUSY        = 2,
    NW_CONTROL_NOT_READY   = 3,
    NW_CONTROL_AUTH_FAILED = 4,
    NW_CONTROL_TIMED_OUT   = 5,
    NW_CONTROL_UNSUPPORTED = 6,
    NW_CONTROL_NO_MEMORY   = 7,
    NW_CONTROL_NOT_FOUND   = 8,
    NW_CONTROL_STALE       = 9,
};

enum nw_control_send_result {
    NW_CONTROL_SEND_OK     = 0,
    NW_CONTROL_SEND_AGAIN  = 1,
    NW_CONTROL_SEND_CLOSED = 2,
};

struct nw_control_transport {
    void *context;
    int (*send)(void *context, uint64_t session, const void *bytes, size_t length);
    void (*wake)(void *context);
};

struct nw_control_stats {
    uint64_t active_session;
    uint64_t connections;
    uint64_t disconnections;
    uint64_t accepted;
    uint64_t dispatched;
    uint32_t rx_items;
    uint32_t tx_items;
    uint32_t last_operation;
    uint32_t last_status;
};

int nw_wifi_control_transport_set(const struct nw_control_transport *transport);
int nw_wifi_control_attach(uint64_t *session_out);
void nw_wifi_control_detach(uint64_t session);
int nw_wifi_control_receive(uint64_t session, size_t length,
                            int (*read)(void *source, void *destination, size_t length),
                            void *source);
void nw_wifi_control_writable(uint64_t session);
void nw_wifi_control_stats_get(struct nw_control_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* NW_CONTROL_ENDPOINT_H */
