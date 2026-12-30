/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clients of the Peridot (SM8635) Audio DSP (PeridotAdspProbe.cpp): register GLINK channels by
 * name at any time (before or after ADSP is up). Callbacks execute on the ADSP thread and must
 * not block; sends are queued and transmitted asynchronously on the ADSP thread. */
#ifndef PERIDOT_ADSP_H
#define PERIDOT_ADSP_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PERIDOT_ADSP_MAX_MESSAGE 512u

typedef struct PeridotAdspChannel PeridotAdspChannel;
typedef struct {
    void (*state)(void *context, int up);
    void (*receive)(void *context, const uint8_t *data, uint32_t length);
} PeridotAdspClient;

PeridotAdspChannel *peridot_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                                         int initiator, const PeridotAdspClient *client, void *context);
int peridot_adsp_send(PeridotAdspChannel *channel, const void *data, uint32_t length);
void peridot_adsp_probe(void);
void peridot_battery_probe(void);

extern volatile int32_t native_adsp_stats[16];
extern char native_adsp_text[96];
extern volatile int32_t native_battery_stats[16];
extern volatile int32_t native_charger_stats[16];
extern volatile int32_t native_usb_phy_stats[4];
extern volatile int32_t native_wall_charger_stats[16];

#ifdef __cplusplus
}
#endif
#endif
