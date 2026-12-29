/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F347_SENSOR_SSC: SM8635 (Peridot) ADSP QSH/SSC Sensor Hub (GLINK IPCRTR -> QRTR -> QMI SNS_CLIENT) */
#ifndef PERIDOT_SENSOR_H
#define PERIDOT_SENSOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void peridot_sensor_probe(void);
uint32_t peridot_sensor_status_text(char *buf, uint32_t cap);
const char *peridot_sensor_get_log(uint32_t *outLen);
int peridot_sensor_reprobe(void);
/* PERIDOT_F350_SENSOR_HID + PERIDOT_F528_ALS_PROX_HID: lock-free sample sink for PeridotHidInput
 * (kind: 0=accel milli-m/s^2, 1=gyro milli-rad/s, 2=als(lux,rawPho,rawIr), 3=prox(near,level,reason)) */
typedef void (*peridot_sensor_hid_sink_t)(uint32_t kind, int32_t x, int32_t y, int32_t z, void *ctx);
void peridot_sensor_set_hid_sink(peridot_sensor_hid_sink_t sink, void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_SENSOR_H */
