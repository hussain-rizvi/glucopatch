/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <stdio.h>

#include "ble_out.h"
#include "temperature.h"

#define SAMPLE_STACK_SIZE 1024
#define SAMPLE_PRIORITY   7

/* Default streaming interval; change at runtime with "temprate <ms>". */
#define DEFAULT_RATE_MS 1000U

static const struct device *const tmp117 = DEVICE_DT_GET(DT_NODELABEL(tmp117));

static K_THREAD_STACK_DEFINE(sample_stack, SAMPLE_STACK_SIZE);
static struct k_thread sample_thread;

static K_MUTEX_DEFINE(rate_lock);
static K_SEM_DEFINE(rate_changed, 0, 1);
static uint32_t rate_ms = DEFAULT_RATE_MS;

/* Master gate, driven by the session state machine. Both this and a non-zero
 * rate are needed before the sampling thread does any work.
 */
static bool streaming_enabled;

/* Serialises bus access between the streaming thread and one-off reads. */
static K_MUTEX_DEFINE(read_lock);

int temperature_read(int32_t *millicelsius)
{
	struct sensor_value value;
	int ret;

	k_mutex_lock(&read_lock, K_FOREVER);

	ret = sensor_sample_fetch(tmp117);
	if (ret == 0) {
		ret = sensor_channel_get(tmp117, SENSOR_CHAN_AMBIENT_TEMP, &value);
	}

	k_mutex_unlock(&read_lock);

	if (ret < 0) {
		return ret;
	}

	/* val1 is whole degrees, val2 is millionths; both are signed and both
	 * carry the sign below freezing.
	 */
	if (millicelsius != NULL) {
		*millicelsius = value.val1 * 1000 + value.val2 / 1000;
	}

	return 0;
}

int temperature_report(void)
{
	char line[32];
	int32_t millicelsius;
	int ret = temperature_read(&millicelsius);

	if (ret < 0) {
		ble_log("Temperature read failed: %d", ret);
		return ret;
	}

	snprintf(line, sizeof(line), "temp mc=%d", millicelsius);

	return ble_out_line(line);
}

static void sample_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		uint32_t interval;
		bool enabled;

		k_mutex_lock(&rate_lock, K_FOREVER);
		interval = rate_ms;
		enabled = streaming_enabled;
		k_mutex_unlock(&rate_lock);

		if (!enabled || interval == 0U) {
			k_sem_take(&rate_changed, K_FOREVER);
			continue;
		}

		/* An early wake means the rate changed; re-read it. */
		if (k_sem_take(&rate_changed, K_MSEC(interval)) == 0) {
			continue;
		}

		(void)temperature_report();
	}
}

int temperature_init(void)
{
	if (!device_is_ready(tmp117)) {
		ble_log("TMP117 not ready");
		return -ENODEV;
	}

	k_thread_create(&sample_thread, sample_stack, K_THREAD_STACK_SIZEOF(sample_stack),
			sample_thread_fn, NULL, NULL, NULL, SAMPLE_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&sample_thread, "tmp_sample");

	return 0;
}

int temperature_set_enabled(bool enable)
{
	k_mutex_lock(&rate_lock, K_FOREVER);
	streaming_enabled = enable;
	k_mutex_unlock(&rate_lock);

	k_sem_give(&rate_changed);

	return 0;
}

int temperature_set_rate(uint32_t interval_ms)
{
	if (interval_ms != 0U &&
	    (interval_ms < TEMPERATURE_RATE_MS_MIN ||
	     interval_ms > TEMPERATURE_RATE_MS_MAX)) {
		return -EINVAL;
	}

	k_mutex_lock(&rate_lock, K_FOREVER);
	rate_ms = interval_ms;
	k_mutex_unlock(&rate_lock);

	k_sem_give(&rate_changed);

	return 0;
}

uint32_t temperature_get_rate(void)
{
	uint32_t interval;

	k_mutex_lock(&rate_lock, K_FOREVER);
	interval = rate_ms;
	k_mutex_unlock(&rate_lock);

	return interval;
}
