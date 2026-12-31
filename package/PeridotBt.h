/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F310_WCN6750_BT: SM8635 QUPv3_1 SE2 HS-UART + WCN6750 (Moselle) Bluetooth Bring-up */
#ifndef PERIDOT_BT_H
#define PERIDOT_BT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start WCN6750 Bluetooth hardware bring-up worker (idempotent, non-blocking). */
void peridot_bt_probe(void);

/* Format concise one-line status for USB serial [s] / [z]. */
uint32_t peridot_bt_status_text(char *buf, uint32_t cap);

/* Return pointer & length of ring-buffered Bluetooth bring-up & BLE scan log. */
const char *peridot_bt_get_log(uint32_t *outLen);

/* Trigger an active BLE scan for durationMs (500..10000 ms, default 3000 ms). */
int peridot_bt_trigger_scan(uint32_t durationMs);

/* Copy 16-word diagnostic stats snapshot. */
void peridot_bt_get_stats(uint32_t out[16]);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_BT_H */
