/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Standalone QSH/ADSP sensor IOHIDDevice bridge for Peridot (SM8635).
 * Completely decoupled from touch (TouchBoard.h, TouchProbe.cpp, HidInputProbe.cpp,
 * drivers/ShengHidInput/NativeHidInput.cpp), buttons, and diagnostic HUD.
 */
#ifndef PERIDOT_SENSOR_HID_H
#define PERIDOT_SENSOR_HID_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-arg gated (`peridot-sensor-hid=1`): registers standalone IOHIDDevice instances
 * for Accelerometer, Gyroscope, Orientation, 6-Axis DeviceMotion, Proximity, and ALS,
 * and installs the lock-free sample sink with PeridotSensor. */
void peridot_sensor_hid_probe(void);
uint32_t peridot_sensor_hid_status_text(char *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif /* PERIDOT_SENSOR_HID_H */
