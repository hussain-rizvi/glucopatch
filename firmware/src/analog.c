/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <stdio.h>

#include "analog.h"
#include "ble_out.h"

#define SAMPLE_STACK_SIZE 1024
#define SAMPLE_PRIORITY   7

/* Default streaming interval; change at runtime with "adcrate <ms>". */
#define DEFAULT_RATE_MS 1000U

static const struct adc_dt_spec adc_ch = ADC_DT_SPEC_GET(DT_PATH(zephyr_user));

static K_THREAD_STACK_DEFINE(sample_stack, SAMPLE_STACK_SIZE);
static struct k_thread sample_thread;

static K_MUTEX_DEFINE(rate_lock);
static K_SEM_DEFINE(rate_changed, 0, 1);
static uint32_t rate_ms = DEFAULT_RATE_MS;

/* Master gate, driven by the session state machine. Both this and a non-zero
 * rate are needed before the sampling thread does any work.
 */
static bool streaming_enabled;

/* Serialises adc_read_dt() between the streaming thread and one-off reads. */
static K_MUTEX_DEFINE(read_lock);

int analog_read(int32_t *raw, int32_t *millivolts)
{
	int16_t sample = 0;
	int32_t value;
	int32_t mv;
	struct adc_sequence sequence = {
		.buffer = &sample,
		.buffer_size = sizeof(sample),
	};
	int ret;

	k_mutex_lock(&read_lock, K_FOREVER);

	ret = adc_sequence_init_dt(&adc_ch, &sequence);
	if (ret == 0) {
		ret = adc_read_dt(&adc_ch, &sequence);
	}

	k_mutex_unlock(&read_lock);

	if (ret < 0) {
		return ret;
	}

	value = sample;
	mv = value;

	/*
	 * The SAADC is differential in hardware. With only zephyr,input-positive
	 * set, the driver runs it single-ended and clamps negative samples to 0,
	 * so raw counts are always 0..4095 here.
	 *
	 * Conversion uses the VDD/4 reference and 1/4 gain from the overlay:
	 * mv = raw * 825 * 4 / 4096, i.e. full scale is the nominal 3.3 V supply.
	 * Raw counts are ratiometric and stay valid as VDD moves; the millivolt
	 * figure is only as accurate as that nominal supply.
	 */
	if (adc_raw_to_millivolts_dt(&adc_ch, &mv) < 0) {
		mv = 0;
	}

	if (raw != NULL) {
		*raw = value;
	}
	if (millivolts != NULL) {
		*millivolts = mv;
	}

	return 0;
}

int analog_report(void)
{
	char line[48];
	int32_t raw;
	int32_t mv;
	int ret = analog_read(&raw, &mv);

	if (ret < 0) {
		ble_log("ADC read failed: %d", ret);
		return ret;
	}

	snprintf(line, sizeof(line), "adc raw=%d mv=%d", raw, mv);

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

		(void)analog_report();
	}
}

int analog_init(void)
{
	int ret;

	if (!adc_is_ready_dt(&adc_ch)) {
		ble_log("ADC device not ready");
		return -ENODEV;
	}

	ret = adc_channel_setup_dt(&adc_ch);
	if (ret < 0) {
		ble_log("ADC channel setup failed: %d", ret);
		return ret;
	}

	k_thread_create(&sample_thread, sample_stack, K_THREAD_STACK_SIZEOF(sample_stack),
			sample_thread_fn, NULL, NULL, NULL, SAMPLE_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&sample_thread, "adc_sample");

	return 0;
}

int analog_set_enabled(bool enable)
{
	k_mutex_lock(&rate_lock, K_FOREVER);
	streaming_enabled = enable;
	k_mutex_unlock(&rate_lock);

	k_sem_give(&rate_changed);

	return 0;
}

int analog_set_rate(uint32_t interval_ms)
{
	if (interval_ms != 0U &&
	    (interval_ms < ANALOG_RATE_MS_MIN || interval_ms > ANALOG_RATE_MS_MAX)) {
		return -EINVAL;
	}

	k_mutex_lock(&rate_lock, K_FOREVER);
	rate_ms = interval_ms;
	k_mutex_unlock(&rate_lock);

	k_sem_give(&rate_changed);

	return 0;
}

uint32_t analog_get_rate(void)
{
	uint32_t interval;

	k_mutex_lock(&rate_lock, K_FOREVER);
	interval = rate_ms;
	k_mutex_unlock(&rate_lock);

	return interval;
}
