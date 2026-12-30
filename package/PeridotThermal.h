/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F296_THERMAL_SCHED: Qualcomm SM8635 (Cliffs) TSENS v2 (35 sensors) + Stock Thermal Mitigation */
#ifndef PERIDOT_THERMAL_H
#define PERIDOT_THERMAL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PERIDOT_TSENS_CTRL_COUNT   3u
#define PERIDOT_TSENS_TOTAL_COUNT 35u /* tsens0=14 + tsens1=16 + tsens2=5 */

typedef struct {
    int32_t soc_max_mc;    /* Max across all 35 TSENS sensors (milli-Celsius) */
    int32_t silver_max_mc; /* tsens1[1..3]: A520 x3 */
    int32_t gold_max_mc;   /* tsens0[3..10]: A720 x4 (2 sensors/core) */
    int32_t prime_max_mc;  /* tsens0[11..13]: X4 x1 (3 sensors) */
    int32_t gpu_max_mc;    /* tsens1[8..11]: Adreno 735 gpuss-0..3 */
    int32_t ddr_mc;        /* tsens1[13]: ddr */
    int32_t nsp_max_mc;    /* tsens1[4..7]: nsphvx/nsphmx */
    int32_t aoss_max_mc;   /* tsens0[0], tsens1[0], tsens2[0] */
    int32_t batt_mc;       /* Battery temperature from PeridotBattery (mC) */
    uint32_t thermal_level;       /* 0=Normal, 1=Mild, 2=Moderate, 3=Heavy, 4=Emergency */
    uint32_t thermal_enabled;     /* 1=active mitigation, 0=monitor-only */
    uint32_t sensors_online;      /* Total valid sensors read on last poll */
    uint32_t cpu_cap_khz[3];      /* Thermal freq cap for d0(A520), d1(A720), d2(X4) */
    uint32_t l3_cap_khz;          /* Thermal freq cap for L3 */
    uint32_t gpu_max_opp;         /* Thermal OPP cap for Adreno 735 */
    uint32_t gpu_max_bw;          /* Thermal BW cap for Adreno 735 */
    uint32_t ctrl_hw_ver[3];      /* SROT_HW_VER for tsens0/1/2 */
    uint32_t ctrl_en_mask[3];     /* SROT_CTRL SENSOR_EN bitmask for tsens0/1/2 */
    uint32_t poll_count;          /* Total completed TSENS scans */
    uint32_t mit_transitions;     /* Thermal level change count */
    int32_t  peak_soc_mc;         /* Historical max SoC temp seen (mC) */
    uint32_t peak_sensor_idx;     /* Flat sensor index of peak_soc_mc */
    uint32_t max_level_seen;      /* Highest thermal level reached */
} PeridotThermalSnapshot;

/* Probe & start TSENS v2 driver + PeridotThermal IOService (idempotent). */
void peridot_thermal_probe(void);
void peridot_thermal_start(void);

/* Refresh TSENS v2 hardware registers (rate-limited safe to call from PM loop or worker). */
void peridot_thermal_sample(void);

/* Read latest thermal snapshot & active mitigation caps. Returns 1 if TSENS ready. */
int peridot_thermal_get_snapshot(PeridotThermalSnapshot *out);

/* Convenience getters for battery / scheduler / serial console. */
uint32_t peridot_thermal_get_level(void);
uint32_t peridot_thermal_toggle_mitigation(void);
uint32_t peridot_thermal_status_text(char *buf, uint32_t cap);
uint32_t peridot_thermal_dump_all_sensors(char *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_THERMAL_H */
