/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * BLE control front end for the PWM group engine. Commands arrive as newline
 * terminated ASCII over the Nordic UART Service; every reply is a single
 * "status key=value ..." line, or "err <command>" if the command was rejected.
 * Log output is streamed as "log <text>" lines, and a running session pushes
 * "tick left=<seconds>" once a second so the client's countdown stays live.
 *
 *   duty <0..80>        duty cycle in percent, both wavelengths
 *   duty860 / duty960   duty cycle for one wavelength only, 0..80 percent.
 *                       The two wavelengths are independent.
 *   period <ns>         PWM period in nanoseconds, both wavelengths
 *   period860 / period960  period for one wavelength only
 *   dwell <ms>          how long each pair stays on while cycling
 *   group <0..6>        hold one pair on (0 = all off); stops cycling
 *   cycle <0|1>         stop or start cycling through the pairs
 *   status              report current settings
 *   adc                 one analog reading from P0.02
 *   adcrate <ms>        analog streaming interval, 0 to stop
 *   temp                one TMP117 reading, replied as "temp mc=<millicelsius>"
 *   temprate <ms>       temperature streaming interval, 0 to stop
 *   hold <ms>           button hold needed to start a session
 *   length <ms>         session duration
 *
 * The radio only advertises while a session is running; see session.c for the
 * button gating.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <bluetooth/services/nus.h>

#include "analog.h"
#include "ble_out.h"
#include "pwm_groups.h"
#include "session.h"
#include "temperature.h"

#define CMD_MAX_LEN   48
#define CMD_QUEUE_LEN 8
#define RESP_MAX_LEN  BLE_OUT_LINE_MAX

#define CMD_STACK_SIZE 1024
#define CMD_PRIORITY   7

K_MSGQ_DEFINE(cmd_msgq, CMD_MAX_LEN, CMD_QUEUE_LEN, 4);

static K_THREAD_STACK_DEFINE(cmd_stack, CMD_STACK_SIZE);
static struct k_thread cmd_thread;

static void send_status(void)
{
	char resp[RESP_MAX_LEN];
	size_t len = pwm_groups_status(resp, sizeof(resp));

	if (len < sizeof(resp) - 1U) {
		snprintf(resp + len, sizeof(resp) - len,
			 " adcrate=%u temprate=%u session=%u left=%u hold=%u length=%u",
			 analog_get_rate(), temperature_get_rate(),
			 session_is_active() ? 1U : 0U, session_remaining_s(),
			 session_get_hold_ms(), session_get_length_ms());
	}

	ble_out_line(resp);
}

/*
 * Parse and run one command line. The reply is the full status line, so the
 * client always sees the resulting state rather than just an acknowledgement.
 */
static void handle_command(char *line)
{
	char *arg = strchr(line, ' ');
	long value = 0;
	bool has_value = false;
	int ret;

	if (arg != NULL) {
		char *end;

		*arg++ = '\0';
		value = strtol(arg, &end, 10);
		has_value = (end != arg);
	}

	if (strcmp(line, "status") == 0) {
		send_status();
		return;
	}

	/* One-shot readings reply with their own line, not a status line. */
	if (strcmp(line, "adc") == 0) {
		analog_report();
		return;
	}

	if (strcmp(line, "temp") == 0) {
		temperature_report();
		return;
	}

	if (!has_value) {
		ret = -EINVAL;
	} else if (strcmp(line, "duty") == 0) {
		ret = (value < 0 || value > UINT8_MAX) ? -EINVAL :
			pwm_groups_set_duty(PWM_SIDE_BOTH, (uint8_t)value);
	} else if (strcmp(line, "duty860") == 0) {
		ret = (value < 0 || value > UINT8_MAX) ? -EINVAL :
			pwm_groups_set_duty(PWM_SIDE_IR860, (uint8_t)value);
	} else if (strcmp(line, "duty960") == 0) {
		ret = (value < 0 || value > UINT8_MAX) ? -EINVAL :
			pwm_groups_set_duty(PWM_SIDE_IR960, (uint8_t)value);
	} else if (strcmp(line, "period") == 0) {
		ret = (value < 0) ? -EINVAL :
			pwm_groups_set_period(PWM_SIDE_BOTH, (uint32_t)value);
	} else if (strcmp(line, "period860") == 0) {
		ret = (value < 0) ? -EINVAL :
			pwm_groups_set_period(PWM_SIDE_IR860, (uint32_t)value);
	} else if (strcmp(line, "period960") == 0) {
		ret = (value < 0) ? -EINVAL :
			pwm_groups_set_period(PWM_SIDE_IR960, (uint32_t)value);
	} else if (strcmp(line, "dwell") == 0) {
		ret = (value < 0) ? -EINVAL : pwm_groups_set_dwell((uint32_t)value);
	} else if (strcmp(line, "group") == 0) {
		ret = (value < 0 || value > PWM_GROUP_COUNT) ? -EINVAL :
			pwm_groups_select((uint8_t)value);
	} else if (strcmp(line, "cycle") == 0) {
		ret = pwm_groups_set_cycling(value != 0);
	} else if (strcmp(line, "adcrate") == 0) {
		ret = (value < 0) ? -EINVAL : analog_set_rate((uint32_t)value);
	} else if (strcmp(line, "temprate") == 0) {
		ret = (value < 0) ? -EINVAL : temperature_set_rate((uint32_t)value);
	} else if (strcmp(line, "hold") == 0) {
		ret = (value < 0) ? -EINVAL : session_set_hold_ms((uint32_t)value);
	} else if (strcmp(line, "length") == 0) {
		ret = (value < 0) ? -EINVAL : session_set_length_ms((uint32_t)value);
	} else {
		ret = -ENOTSUP;
	}

	if (ret < 0) {
		char resp[RESP_MAX_LEN];

		snprintf(resp, sizeof(resp), "err %s", line);
		ble_out_line(resp);
		return;
	}

	send_status();
}

static void cmd_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		char line[CMD_MAX_LEN];

		k_msgq_get(&cmd_msgq, line, K_FOREVER);
		line[sizeof(line) - 1U] = '\0';
		handle_command(line);
	}
}

/*
 * Runs in the Bluetooth RX context, so it only reassembles lines and hands
 * them to the command thread. Writes may be split across notifications and a
 * single write may carry several commands.
 */
static void nus_received(struct bt_conn *conn, const uint8_t *const data, uint16_t len)
{
	static char line[CMD_MAX_LEN];
	static size_t pos;

	ARG_UNUSED(conn);

	for (uint16_t i = 0; i < len; i++) {
		char c = (char)data[i];

		if (c == '\r') {
			continue;
		}

		if (c == '\n') {
			line[pos] = '\0';
			if (pos > 0U && k_msgq_put(&cmd_msgq, line, K_NO_WAIT) != 0) {
				ble_log("Command queue full, dropped");
			}
			pos = 0U;
			continue;
		}

		if (pos < sizeof(line) - 1U) {
			line[pos++] = c;
		}
	}
}

static struct bt_nus_cb nus_cb = {
	.received = nus_received,
};

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0U) {
		ble_log("Connection failed: %u", err);
		return;
	}

	ble_out_set_conn(conn);
	ble_log("Connected");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);

	ble_out_set_conn(NULL);
	ble_log("Disconnected: %u", reason);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

/*
 * Registers the NUS callbacks only. The controller itself is left down; the
 * session state machine enables and disables the radio, so nothing Bluetooth
 * related is powered while the device is idle.
 *
 * bt_nus_init() only stores callback pointers and the GATT service is
 * statically defined, so this is safe before bt_enable().
 */
static int ble_init(void)
{
	int ret = bt_nus_init(&nus_cb);

	if (ret < 0) {
		ble_log("NUS init failed: %d", ret);
	}

	return ret;
}

int main(void)
{
	/* Started first so early messages are queued for the first client. */
	ble_out_init();

	if (pwm_groups_init() < 0) {
		return 0;
	}

	/* Non-fatal: the PWM side stays usable without either sensor. */
	if (analog_init() < 0) {
		ble_log("Continuing without analog input");
	}

	if (temperature_init() < 0) {
		ble_log("Continuing without temperature sensor");
	}

	if (ble_init() < 0) {
		return 0;
	}

	k_thread_create(&cmd_thread, cmd_stack, K_THREAD_STACK_SIZEOF(cmd_stack),
			cmd_thread_fn, NULL, NULL, NULL, CMD_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&cmd_thread, "nus_cmd");

	if (session_init() < 0) {
		return 0;
	}

	ble_log("Idle, hold the button %u ms to start", session_get_hold_ms());

	return 0;
}
