/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Analog input on P0.02 (SAADC AIN0). Samples are streamed to the connected
 * BLE client as "adc raw=<counts> mv=<millivolts>" lines.
 */

#ifndef ANALOG_H_
#define ANALOG_H_

#include <stdbool.h>
#include <stdint.h>

/* Streaming interval bounds; 0 stops streaming entirely. */
#define ANALOG_RATE_MS_MIN 10U
#define ANALOG_RATE_MS_MAX 3600000U

/* Configure the channel and start the sampling thread. Streaming comes up
 * disabled, so nothing is sampled until a session starts.
 */
int analog_init(void);

/* Master on/off for streaming, owned by the session state machine. The SAADC
 * only draws current while a conversion runs, so a parked thread means the
 * converter is idle too. One-shot reads are unaffected.
 */
int analog_set_enabled(bool enable);

/* Take one reading. Either output pointer may be NULL. */
int analog_read(int32_t *raw, int32_t *millivolts);

/* Queue one reading for the connected client. */
int analog_report(void);

/* Streaming interval in milliseconds, or 0 to stop. */
int analog_set_rate(uint32_t interval_ms);

uint32_t analog_get_rate(void);

#endif /* ANALOG_H_ */
