/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PERIDOT_F264_P4_AUDIO: Peridot (SM8635) AudioReach GPR/PRM/TDM-LPAIF_VA + AW88261 telemetry header. */
#ifndef PERIDOT_AUDIOREACH_H
#define PERIDOT_AUDIOREACH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

void peridot_audioreach_init(void);
void peridot_audioreach_poll(void);
void peridot_audioreach_prewarm(void);
void peridot_audioreach_flush(void);
uint32_t peridot_audioreach_fifo_free(void);
void peridot_audioreach_feed_pcm(const int16_t *frames, uint32_t frameCount);
void peridot_audioreach_trigger_tone(uint32_t durationMs);
void peridot_audioreach_trigger_tone_loud(uint32_t durationMs);
uint32_t peridot_audioreach_cycle_tdm(void);
uint32_t peridot_audioreach_cycle_chan(void);
uint32_t peridot_audioreach_cycle_gain(void);
uint32_t peridot_audioreach_cycle_bclk(void);
void peridot_audioreach_dump_amps(uint16_t outL[8], uint16_t outR[8]);
uint32_t peridot_audioreach_cycle_amp_fmt(void);
void peridot_audioreach_trigger_silence(uint32_t durationMs);
void peridot_audioreach_reset_audio(void);
uint32_t peridot_audioreach_cycle_pcm_geom(void);
int peridot_audioreach_write_amp_reg(uint32_t mask, uint8_t reg, uint16_t val, uint16_t *rbL, uint16_t *rbR);
/* PERIDOT_F472_WCD937X: queue a WCD937x/SoundWire probe on the audio worker; status text for the serial console. */
void peridot_audioreach_probe_wcd937x(void);
uint32_t peridot_audioreach_wcd_status_text(char *out, uint32_t cap);
/* PERIDOT_F495_HAL_MIC_CAPTURE: continuous WCD9375/ADSP capture stream -> shared mono S16LE ring */
void peridot_audioreach_bind_in_ring(int16_t *ring, uint32_t ringMask,
                                     volatile uint64_t *writeFramePtr, volatile uint32_t *statePtr);
void peridot_audioreach_request_capture(uint32_t enable);
uint32_t peridot_audioreach_capture_state(void);
/* STAGE1B_ROUTE_DIAG: pinned AW88261 route telemetry line */
uint32_t peridot_audioreach_route_diag(char *out, uint32_t cap);
void peridot_audio_probe(void);
void peridot_audio_start(uint32_t mode);

extern volatile int32_t  native_audio_stats[16];
extern volatile int32_t  native_audio_hw_stats[16];
extern volatile uint32_t native_audio_amp_stats[16];
extern volatile uint32_t native_audio_dsp_stats[16];
extern char native_audio_text[96];

#ifdef __cplusplus
}
#endif
#endif
