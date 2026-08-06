/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Six emitter pairs, driven one pair at a time. Each pair holds one 860 nm
 * emitter and one 960 nm emitter, addressed as ir860nm_1..ir860nm_6 and
 * ir960nm_1..ir960nm_6.
 *
 * All 860 nm emitters share one period and duty, all 960 nm emitters share
 * another, so the two wavelengths run independently of each other.
 *
 * The engine either holds a single pair on or cycles through them on a dwell
 * timer. Switching pairs moves both wavelengths together.
 */

#ifndef PWM_GROUPS_H_
#define PWM_GROUPS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Pairs are addressed as 1..6; 0 means "nothing driven". */
#define PWM_GROUP_COUNT 6
#define PWM_GROUP_NONE  0U

/*
 * Period limits. The nRF PWM counter runs at 16 MHz with a maximum prescaler
 * of 128 and a 15-bit countertop, so the usable period range is roughly
 * 190 ns to 262 ms. The lower bound is kept at 500 ns to leave at least a
 * handful of duty-cycle steps.
 */
#define PWM_PERIOD_NS_MIN 500U
#define PWM_PERIOD_NS_MAX 262000000U

/*
 * The two duty cycles are independent of each other. Neither may exceed 80%.
 */
#define PWM_DUTY_PERCENT_MIN 0U
#define PWM_DUTY_PERCENT_MAX 80U

/* Which wavelength a setting applies to. */
enum pwm_side {
	PWM_SIDE_IR860,
	PWM_SIDE_IR960,
	PWM_SIDE_BOTH,
};

/* Start the engine: validates the PWM devices, parks every emitter off and
 * spawns the cycling thread. The engine comes up disabled, so nothing is
 * driven until pwm_groups_set_enabled(true). Returns 0 on success, negative
 * errno otherwise.
 */
int pwm_groups_init(void);

/* Master on/off, owned by the session state machine. While disabled every
 * emitter sits at zero duty regardless of the settings below, and the cycling
 * timer is parked. Enabling starts the sequence at pair 1.
 */
int pwm_groups_set_enabled(bool enable);

/* Duty cycle for one wavelength or both, 0..PWM_DUTY_PERCENT_MAX. The two
 * wavelengths are set independently; changing one leaves the other alone.
 * Applies to the active pair immediately.
 *
 * Resolution is bounded by that wavelength's period. At the default 1 us the
 * counter has only 16 steps, so values are truncated to the nearest step below
 * and the realised duties no longer sum to 100%; at 100 us it has 1600 steps
 * and every whole percent is exact.
 */
int pwm_groups_set_duty(enum pwm_side side, uint8_t percent);

/* PWM period in nanoseconds for one wavelength or both. */
int pwm_groups_set_period(enum pwm_side side, uint32_t period_ns);

/* How long each pair stays on while cycling, in milliseconds. */
int pwm_groups_set_dwell(uint32_t dwell_ms);

/* Hold a single pair on (1..6) or turn everything off (PWM_GROUP_NONE).
 * Stops cycling.
 */
int pwm_groups_select(uint8_t group);

/* Start or stop cycling through the pairs. */
int pwm_groups_set_cycling(bool enable);

/* Write a "status key=value ..." line into buf, with no trailing newline so
 * the caller can append its own fields. Returns bytes written.
 */
size_t pwm_groups_status(char *buf, size_t buf_len);

#endif /* PWM_GROUPS_H_ */
