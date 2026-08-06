/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <stdio.h>

#include "ble_out.h"
#include "pwm_groups.h"

/*
 * Channel-to-pin mapping comes from pwm0..pwm3_app_default in the board
 * overlay. A PWM instance has four channels sharing one counter, so the six
 * emitters of a wavelength span two instances: pwm0+pwm1 carry the 860 nm
 * emitters and pwm2+pwm3 the 960 nm ones. The paired instances are always
 * programmed with the same period and duty, which is what makes a wavelength
 * behave as one.
 *
 *   pair   860 nm            960 nm
 *   1      ir860nm_1 P0.06   ir960nm_1 P0.15
 *   2      ir860nm_2 P0.08   ir960nm_2 P0.17
 *   3      ir860nm_3 P1.08   ir960nm_3 P0.20
 *   4      ir860nm_4 P0.14   ir960nm_4 P0.24
 *   5      ir860nm_5 P0.13   ir960nm_5 P0.25
 *   6      ir860nm_6 P0.16   ir960nm_6 P0.26
 */
#define PWM0 DEVICE_DT_GET(DT_NODELABEL(pwm0))
#define PWM1 DEVICE_DT_GET(DT_NODELABEL(pwm1))
#define PWM2 DEVICE_DT_GET(DT_NODELABEL(pwm2))
#define PWM3 DEVICE_DT_GET(DT_NODELABEL(pwm3))

#define CYCLE_STACK_SIZE 768
#define CYCLE_PRIORITY   7

struct pwm_output {
	const struct device *dev;
	uint32_t channel;
};

struct pwm_group {
	struct pwm_output ir860;
	struct pwm_output ir960;
};

static const struct pwm_group groups[PWM_GROUP_COUNT] = {
	{ { PWM0, 0 }, { PWM2, 0 } },
	{ { PWM0, 1 }, { PWM2, 1 } },
	{ { PWM0, 2 }, { PWM2, 2 } },
	{ { PWM0, 3 }, { PWM2, 3 } },
	{ { PWM1, 0 }, { PWM3, 0 } },
	{ { PWM1, 1 }, { PWM3, 1 } },
};

static const char *const side_name[] = {
	[PWM_SIDE_IR860] = "ir860nm",
	[PWM_SIDE_IR960] = "ir960nm",
};

/* Per-wavelength waveform settings. */
struct side_config {
	uint32_t period_ns;
	uint8_t duty_percent;
};

static struct {
	struct side_config side[2];   /* indexed by enum pwm_side */
	uint32_t dwell_ms;
	uint8_t active;
	bool cycling;
	bool enabled;   /* master gate, driven by the session state machine */
} state = {
	/*
	 * 1 us period (1 MHz) on both wavelengths, 40% and 60% duty. The two
	 * are independent; these are just starting points.
	 *
	 * The 16 MHz PWM counter gives only 16 counts per period here, so duty
	 * resolves in steps of 6.25% and requests are rounded down: 40% emits
	 * 6 counts (37.5%) and 60% emits 9 counts (56.25%). Lengthening the
	 * period is the only way to recover that accuracy - at 100 us every
	 * whole percent is exact.
	 */
	.side = {
		[PWM_SIDE_IR860] = { .period_ns = 1000U, .duty_percent = 40U },
		[PWM_SIDE_IR960] = { .period_ns = 1000U, .duty_percent = 60U },
	},
	.dwell_ms = 5000U,
	.active = PWM_GROUP_NONE,
	.cycling = true,
	.enabled = false,
};

static K_MUTEX_DEFINE(state_lock);

/* Given when the dwell timing or pair selection changes, so the cycling
 * thread re-evaluates instead of sitting out the rest of its sleep. Duty and
 * period changes take effect directly and do not disturb the timer.
 */
static K_SEM_DEFINE(state_changed, 0, 1);

static K_THREAD_STACK_DEFINE(cycle_stack, CYCLE_STACK_SIZE);
static struct k_thread cycle_thread;

/* All *_locked() helpers require state_lock to be held. */

static const struct pwm_output *group_output(const struct pwm_group *g, enum pwm_side side)
{
	return (side == PWM_SIDE_IR860) ? &g->ir860 : &g->ir960;
}

static uint32_t pulse_ns_locked(enum pwm_side side)
{
	const struct side_config *cfg = &state.side[side];

	return (uint32_t)(((uint64_t)cfg->period_ns * cfg->duty_percent) / 100U);
}

/* Drive one wavelength of one pair, either at its configured duty or off. */
static int side_apply_locked(uint8_t group, enum pwm_side side, bool on)
{
	const struct pwm_group *g = &groups[group - 1U];
	const struct pwm_output *out = group_output(g, side);
	uint32_t pulse = on ? pulse_ns_locked(side) : 0U;
	int ret = pwm_set(out->dev, out->channel, state.side[side].period_ns, pulse,
			  PWM_POLARITY_NORMAL);

	if (ret < 0) {
		ble_log("%s_%u failed: %d", side_name[side], group, ret);
	}

	return ret;
}

static int group_apply_locked(uint8_t group, bool on)
{
	int ret = side_apply_locked(group, PWM_SIDE_IR860, on);
	int ret_960 = side_apply_locked(group, PWM_SIDE_IR960, on);

	return (ret < 0) ? ret : ret_960;
}

/* Re-apply the current period and duty to whichever pair is driven. */
static int refresh_locked(void)
{
	if (state.active == PWM_GROUP_NONE) {
		return 0;
	}

	return group_apply_locked(state.active, state.enabled);
}

static int set_active_locked(uint8_t group)
{
	int ret = 0;

	if (state.active != PWM_GROUP_NONE && state.active != group) {
		ret = group_apply_locked(state.active, false);
	}

	state.active = group;

	/* While the master gate is off the pair is selected but not driven. */
	if (group != PWM_GROUP_NONE) {
		ret = group_apply_locked(group, state.enabled);
	}

	return ret;
}

static void cycle_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		bool cycling;
		uint32_t dwell;

		k_mutex_lock(&state_lock, K_FOREVER);
		cycling = state.cycling && state.enabled;
		dwell = state.dwell_ms;
		k_mutex_unlock(&state_lock);

		if (!cycling) {
			k_sem_take(&state_changed, K_FOREVER);
			continue;
		}

		/* An early wake means the configuration changed, so start the
		 * turn over rather than advancing to the next pair.
		 */
		if (k_sem_take(&state_changed, K_MSEC(dwell)) == 0) {
			continue;
		}

		k_mutex_lock(&state_lock, K_FOREVER);
		if (state.cycling && state.enabled) {
			set_active_locked(state.active % PWM_GROUP_COUNT + 1U);
		}
		k_mutex_unlock(&state_lock);
	}
}

int pwm_groups_init(void)
{
	int ret = 0;

	for (size_t i = 0; i < PWM_GROUP_COUNT; i++) {
		const struct device *devs[] = {
			groups[i].ir860.dev,
			groups[i].ir960.dev,
		};

		for (size_t j = 0; j < ARRAY_SIZE(devs); j++) {
			if (!device_is_ready(devs[j])) {
				ble_log("PWM device %s not ready", devs[j]->name);
				return -ENODEV;
			}
		}
	}

	k_mutex_lock(&state_lock, K_FOREVER);

	/* Park everything off so only one pair is ever driven. */
	for (uint8_t g = 1U; g <= PWM_GROUP_COUNT; g++) {
		ret = group_apply_locked(g, false);
		if (ret < 0) {
			k_mutex_unlock(&state_lock);
			return ret;
		}
	}

	/* Nothing is driven until the session state machine enables us. */
	k_mutex_unlock(&state_lock);

	k_thread_create(&cycle_thread, cycle_stack, K_THREAD_STACK_SIZEOF(cycle_stack),
			cycle_thread_fn, NULL, NULL, NULL, CYCLE_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&cycle_thread, "pwm_cycle");

	return ret;
}

int pwm_groups_set_enabled(bool enable)
{
	int ret = 0;

	k_mutex_lock(&state_lock, K_FOREVER);
	state.enabled = enable;

	if (enable) {
		/* Start the sequence at pair 1 rather than mid-rotation. */
		ret = set_active_locked(1U);
	} else if (state.active != PWM_GROUP_NONE) {
		ret = group_apply_locked(state.active, false);
		state.active = PWM_GROUP_NONE;
	}

	k_mutex_unlock(&state_lock);

	k_sem_give(&state_changed);

	return ret;
}

int pwm_groups_set_duty(enum pwm_side side, uint8_t percent)
{
	int ret;

	if (percent > PWM_DUTY_PERCENT_MAX) {
		return -EINVAL;
	}

	k_mutex_lock(&state_lock, K_FOREVER);

	if (side == PWM_SIDE_BOTH) {
		state.side[PWM_SIDE_IR860].duty_percent = percent;
		state.side[PWM_SIDE_IR960].duty_percent = percent;
	} else {
		state.side[side].duty_percent = percent;
	}

	ret = refresh_locked();
	k_mutex_unlock(&state_lock);

	return ret;
}

int pwm_groups_set_period(enum pwm_side side, uint32_t period_ns)
{
	int ret;

	if (period_ns < PWM_PERIOD_NS_MIN || period_ns > PWM_PERIOD_NS_MAX) {
		return -EINVAL;
	}

	k_mutex_lock(&state_lock, K_FOREVER);

	if (side == PWM_SIDE_BOTH) {
		state.side[PWM_SIDE_IR860].period_ns = period_ns;
		state.side[PWM_SIDE_IR960].period_ns = period_ns;
	} else {
		state.side[side].period_ns = period_ns;
	}

	ret = refresh_locked();
	k_mutex_unlock(&state_lock);

	return ret;
}

int pwm_groups_set_dwell(uint32_t dwell_ms)
{
	if (dwell_ms == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&state_lock, K_FOREVER);
	state.dwell_ms = dwell_ms;
	k_mutex_unlock(&state_lock);

	k_sem_give(&state_changed);

	return 0;
}

int pwm_groups_select(uint8_t group)
{
	int ret;

	if (group > PWM_GROUP_COUNT) {
		return -EINVAL;
	}

	k_mutex_lock(&state_lock, K_FOREVER);
	state.cycling = false;
	ret = set_active_locked(group);
	k_mutex_unlock(&state_lock);

	k_sem_give(&state_changed);

	return ret;
}

int pwm_groups_set_cycling(bool enable)
{
	int ret = 0;

	k_mutex_lock(&state_lock, K_FOREVER);
	state.cycling = enable;

	if (enable && state.active == PWM_GROUP_NONE) {
		/* Start the sequence right away rather than after a dwell. */
		ret = set_active_locked(1U);
	}

	k_mutex_unlock(&state_lock);

	k_sem_give(&state_changed);

	return ret;
}

size_t pwm_groups_status(char *buf, size_t buf_len)
{
	int n;

	k_mutex_lock(&state_lock, K_FOREVER);
	n = snprintf(buf, buf_len,
		     "status p860=%u d860=%u p960=%u d960=%u dwell=%u cycle=%u group=%u",
		     state.side[PWM_SIDE_IR860].period_ns,
		     state.side[PWM_SIDE_IR860].duty_percent,
		     state.side[PWM_SIDE_IR960].period_ns,
		     state.side[PWM_SIDE_IR960].duty_percent,
		     state.dwell_ms, state.cycling ? 1U : 0U, state.active);
	k_mutex_unlock(&state_lock);

	if (n < 0) {
		return 0;
	}

	return MIN((size_t)n, buf_len - 1U);
}
