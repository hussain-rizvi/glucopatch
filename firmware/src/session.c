/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <stdio.h>

#include "analog.h"
#include "ble_out.h"
#include "pwm_groups.h"
#include "session.h"
#include "temperature.h"

#define SESSION_STACK_SIZE 1024
#define SESSION_PRIORITY   7

#define BUTTON_POLL_MS 20U
#define BLINK_MS       500U

/* How often the remaining time is pushed to the client. Status lines are only
 * sent in reply to a command, so without this the countdown would sit stale.
 */
#define TICK_MS 1000U

/* Holding the button this long during a session cancels it early. */
#define SESSION_ABORT_MS 5000U

/* Let a final log line reach the client before the link is dropped. */
#define SHUTDOWN_GRACE_MS 150U

static const struct gpio_dt_spec button =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), session_gpios);
static const struct gpio_dt_spec enable_pin =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), enable_gpios);
static const struct gpio_dt_spec led =
	GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

static K_THREAD_STACK_DEFINE(session_stack, SESSION_STACK_SIZE);
static struct k_thread session_thread;

static atomic_t active;
static atomic_t remaining_ms;

/* Single-word values, so atomics are enough and no lock is needed. */
static atomic_t hold_ms = ATOMIC_INIT(SESSION_HOLD_MS_DEFAULT);
static atomic_t length_ms = ATOMIC_INIT(SESSION_LENGTH_MS_DEFAULT);

bool session_is_active(void)
{
	return atomic_get(&active) != 0;
}

uint32_t session_remaining_s(void)
{
	return (uint32_t)atomic_get(&remaining_ms) / 1000U;
}

int session_set_hold_ms(uint32_t ms)
{
	if (ms < SESSION_HOLD_MS_MIN || ms > SESSION_HOLD_MS_MAX) {
		return -EINVAL;
	}

	atomic_set(&hold_ms, (atomic_val_t)ms);

	return 0;
}

uint32_t session_get_hold_ms(void)
{
	return (uint32_t)atomic_get(&hold_ms);
}

int session_set_length_ms(uint32_t ms)
{
	if (ms < SESSION_LENGTH_MS_MIN || ms > SESSION_LENGTH_MS_MAX) {
		return -EINVAL;
	}

	atomic_set(&length_ms, (atomic_val_t)ms);

	return 0;
}

uint32_t session_get_length_ms(void)
{
	return (uint32_t)atomic_get(&length_ms);
}

/* The devicetree flags mark the button active low, so 1 means pressed. */
static bool button_pressed(void)
{
	return gpio_pin_get_dt(&button) == 1;
}

static void session_start(void)
{
	atomic_set(&active, 1);

	gpio_pin_set_dt(&enable_pin, 1);
	gpio_pin_set_dt(&led, 1);   /* lit at once; the run loop blinks it */
	pwm_groups_set_enabled(true);
	analog_set_enabled(true);
	temperature_set_enabled(true);
	ble_out_radio(true);

	ble_log("Session started, %u s", session_get_length_ms() / 1000U);
}

static void session_stop(void)
{
	ble_log("Session ended");

	pwm_groups_set_enabled(false);
	analog_set_enabled(false);
	temperature_set_enabled(false);
	gpio_pin_set_dt(&enable_pin, 0);
	gpio_pin_set_dt(&led, 0);

	/* Give the closing log line a chance to go out before the radio does. */
	k_msleep(SHUTDOWN_GRACE_MS);

	ble_out_radio(false);

	atomic_set(&active, 0);
	atomic_set(&remaining_ms, 0);
}

/* Block until the button has been held down continuously for the hold time. */
static void wait_for_hold(void)
{
	uint32_t held = 0U;

	while (1) {
		if (button_pressed()) {
			held += BUTTON_POLL_MS;
			if (held >= session_get_hold_ms()) {
				return;
			}
		} else {
			/* Any release restarts the count, which also debounces. */
			held = 0U;
		}

		k_msleep(BUTTON_POLL_MS);
	}
}

static void run_session(void)
{
	uint32_t elapsed = 0U;
	uint32_t since_blink = 0U;
	uint32_t since_tick = TICK_MS;   /* push one immediately */
	uint32_t held = 0U;

	/*
	 * The button is still down from starting the session, so the cancel
	 * hold only starts counting once it has been released. Without this a
	 * long start press would roll straight into a cancel.
	 */
	bool abort_armed = false;

	session_start();

	/* Ticks at the button poll rate; the length is re-read every tick so a
	 * change over BLE applies live.
	 */
	while (1) {
		uint32_t length = session_get_length_ms();

		if (elapsed >= length) {
			break;
		}

		if (!button_pressed()) {
			abort_armed = true;
			held = 0U;
		} else if (abort_armed) {
			held += BUTTON_POLL_MS;
			if (held >= SESSION_ABORT_MS) {
				ble_log("Session cancelled by button");
				break;
			}
		}

		if (since_blink >= BLINK_MS) {
			gpio_pin_toggle_dt(&led);
			since_blink = 0U;
		}

		atomic_set(&remaining_ms, (atomic_val_t)(length - elapsed));

		if (since_tick >= TICK_MS) {
			char line[24];

			snprintf(line, sizeof(line), "tick left=%u",
				 (length - elapsed) / 1000U);
			ble_out_line(line);
			since_tick = 0U;
		}

		k_msleep(BUTTON_POLL_MS);
		elapsed += BUTTON_POLL_MS;
		since_blink += BUTTON_POLL_MS;
		since_tick += BUTTON_POLL_MS;
	}

	session_stop();
}

static void session_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		wait_for_hold();
		run_session();

		/* Require a release before another session can be started, so
		 * holding the button through the end does not chain sessions.
		 */
		while (button_pressed()) {
			k_msleep(BUTTON_POLL_MS);
		}
	}
}

int session_init(void)
{
	int ret;

	if (!gpio_is_ready_dt(&button) || !gpio_is_ready_dt(&enable_pin) ||
	    !gpio_is_ready_dt(&led)) {
		ble_log("Session GPIOs not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&button, GPIO_INPUT);
	if (ret < 0) {
		ble_log("Button configure failed: %d", ret);
		return ret;
	}

	/* Both outputs start off and stay off until a session begins. */
	ret = gpio_pin_configure_dt(&enable_pin, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		ble_log("Enable pin configure failed: %d", ret);
		return ret;
	}

	ret = gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	if (ret < 0) {
		ble_log("LED configure failed: %d", ret);
		return ret;
	}

	k_thread_create(&session_thread, session_stack,
			K_THREAD_STACK_SIZEOF(session_stack), session_thread_fn,
			NULL, NULL, NULL, SESSION_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&session_thread, "session");

	return 0;
}
