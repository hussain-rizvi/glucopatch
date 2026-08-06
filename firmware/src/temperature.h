/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * TMP117 temperature sensor on i2c0 (P0.04 SCL, P0.05 SDA), address 0x48.
 * Readings are streamed to the connected BLE client as "temp mc=<millicelsius>"
 * lines.
 *
 * Millidegrees are used rather than a float so the firmware needs no
 * floating-point formatting support; the client scales for display.
 */

#ifndef TEMPERATURE_H_
#define TEMPERATURE_H_

#include <stdbool.h>
#include <stdint.h>

/* Streaming interval bounds; 0 stops streaming entirely. */
#define TEMPERATURE_RATE_MS_MIN 100U
#define TEMPERATURE_RATE_MS_MAX 3600000U

/* Bind the sensor and start the sampling thread. Streaming comes up disabled,
 * so nothing is read until a session starts.
 */
int temperature_init(void);

/* Master on/off for streaming, owned by the session state machine. */
int temperature_set_enabled(bool enable);

/* Take one reading, in thousandths of a degree Celsius. */
int temperature_read(int32_t *millicelsius);

/* Queue one reading for the connected client. */
int temperature_report(void);

/* Streaming interval in milliseconds, or 0 to stop. */
int temperature_set_rate(uint32_t interval_ms);

uint32_t temperature_get_rate(void);

#endif /* TEMPERATURE_H_ */
