/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F385_IRIS_BRINGUP: SM8635 (cliffs) Qualcomm Iris VPU30 (vpu30_2v.mbn) Bring-up & HFI2 */
/* PERIDOT_F387_IRIS_UC: Multi-frame streaming H.264 HW decode + zero-copy IOUserClient API */
#ifndef PERIDOT_IRIS_H
#define PERIDOT_IRIS_H

#include <stdint.h>
#include "PeridotIrisAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct task *task_t;

void peridot_iris_probe(void);
int  peridot_iris_step(void);
uint32_t peridot_iris_status_text(char *buf, uint32_t cap);
const char *peridot_iris_get_log(uint32_t *outLen);

/* Internal bridge between PeridotIris.cpp (VPU30/HFI2 engine) and PeridotIrisService.cpp (IOService/IOUserClient) */
void peridot_iris_service_start(void);
void peridot_iris_uc_get_info(PeridotIrisInfoOut *out);
int32_t peridot_iris_uc_open_session(void *ownerTag, const PeridotIrisOpenIn *in, PeridotIrisOpenOut *out);
int32_t peridot_iris_uc_register_output(void *ownerTag, task_t clientTask, const PeridotIrisRegOutIn *in);
int32_t peridot_iris_uc_submit_and_poll(void *ownerTag, task_t clientTask, const PeridotIrisSubmitIn *in, PeridotIrisSubmitOut *out);
int32_t peridot_iris_uc_requeue_output(void *ownerTag, uint32_t sessionId, uint32_t slotId);
int32_t peridot_iris_uc_drain_flush(void *ownerTag, uint32_t sessionId, uint32_t mode, PeridotIrisSubmitOut *out);
int32_t peridot_iris_uc_close_session(void *ownerTag, uint32_t sessionId);
void    peridot_iris_uc_close_owner(void *ownerTag);
void    peridot_iris_uc_user_log(const char *msg);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_IRIS_H */
