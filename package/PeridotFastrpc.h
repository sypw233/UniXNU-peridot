/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F349_SENSOR_FASTRPC: SM8635 (Peridot) ADSP FastRPC (sensorspd + adsp_default_listener + apps_std) */
#ifndef PERIDOT_FASTRPC_H
#define PERIDOT_FASTRPC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void peridot_fastrpc_probe(void);
uint32_t peridot_fastrpc_status_text(char *buf, uint32_t cap);
const char *peridot_fastrpc_get_log(uint32_t *outLen);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_FASTRPC_H */
