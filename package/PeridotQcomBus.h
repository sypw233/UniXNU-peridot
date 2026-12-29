/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared Qualcomm platform bus primitives for Peridot (SM8635) subsystems (WPSS + ADSP).
 * IPCC (0x406000, SPI 229), Apps RSC DRV 2 (0x17a20000, TCS 1, SPI 5), AOSS QMP (0x0c300000),
 * and SMEM (0x81d00000, TCSR hwlock 3) are single global hardware resources on the SoC; sharing
 * them through locked, interrupt-safe entry points guarantees zero contention between WPSS/Wi-Fi
 * and ADSP/Battery/Audio. */
#ifndef PERIDOT_QCOM_BUS_H
#define PERIDOT_QCOM_BUS_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PERIDOT_LPASS_EV_SMP2P 1u
#define PERIDOT_LPASS_EV_GLINK 2u
#define PERIDOT_MPSS_EV_SMP2P  1u
#define PERIDOT_MPSS_EV_GLINK  2u
#define PERIDOT_WPSS_EV_SMP2P  1u
#define PERIDOT_WPSS_EV_GLINK  2u
#define PERIDOT_WPSS_EV_AOP    4u

typedef void (*PeridotIpccCb)(uint32_t evBits, void *ctx);

/* Ensures SMEM/Mutex/IPCC/AOSS/RSC mappings and IPCC+RSC interrupts are initialized (idempotent). */
bool peridot_qcom_bus_ensure(void);

/* Waits until WPSS bringup finishes (or immediately returns if WPSS is disabled). */
void peridot_qcom_wait_wpss_done(uint32_t timeoutMs);
void peridot_qcom_mark_wpss_done(void);

/* SMEM accessors (peridot_qcom_smem_alloc holds both kernel IOLock and TCSR hwlock 3). */
volatile uint8_t *peridot_qcom_smem_base(uint32_t *outSize);
int peridot_qcom_smem_alloc(uint16_t remotePid, uint16_t item, uint32_t size);
volatile uint8_t *peridot_qcom_smem_find(uint16_t remotePid, uint16_t item, uint32_t *outSize);
volatile uint8_t *peridot_qcom_smem_find_global(uint16_t item, uint32_t *outSize);

/* IPCC LPASS (client 3) doorbell registration, receive-enable, and send. */
void peridot_qcom_ipcc_register_lpass(PeridotIpccCb cb, void *ctx);
void peridot_qcom_ipcc_enable_lpass(void);
/* IPCC MPSS (client 2) doorbell registration and receive-enable. */
void peridot_qcom_ipcc_register_mpss(PeridotIpccCb cb, void *ctx);
void peridot_qcom_ipcc_enable_mpss(void);
/* IPCC WPSS (client 24) doorbell registration and receive-enable (for Batch 6). */
void peridot_qcom_ipcc_register_wpss(PeridotIpccCb cb, void *ctx);
void peridot_qcom_ipcc_enable_wpss(void);
void peridot_qcom_ipcc_send(uint32_t client, uint32_t sig);
uint32_t peridot_qcom_ipcc_irq_count(void);

/* Locked AOSS QMP send (reuses the single open QMP channel). Returns 0 on success. */
int peridot_qcom_qmp_send(const char *msg);
uint32_t peridot_qcom_aoss_status(void);

/* Locked RPMh active TCS request (1..4 commands). Returns 0 on success. */
int peridot_qcom_rpmh_send(const uint32_t *addrs, const uint32_t *vals, unsigned count);
uint32_t peridot_qcom_rsc_drv_id(void);
uint32_t peridot_qcom_rsc_irq_count(void);

/* Global apps_smmu@15000000 SMR/context-bank programming mutex shared by all
 * peripherals (touch recovery, ADSP, audio, WPSS, FastRPC). */
void peridot_qcom_smmu_lock(void);
void peridot_qcom_smmu_unlock(void);
/* Alias for Batch 7/8 callers (PeridotIris, PeridotIpa) — shares the exact same gSmmuLock. */
void peridot_qcom_apps_smmu_lock(void);
void peridot_qcom_apps_smmu_unlock(void);

#ifdef __cplusplus
}
#endif
#endif
