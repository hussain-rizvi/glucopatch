/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci_types.h>
#include <bluetooth/services/nus.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "ble_out.h"

#define TX_QUEUE_LEN  12
#define TX_STACK_SIZE 1024
#define TX_PRIORITY   7

/* bt_nus_send() fails while the stack is out of buffers; a short retry keeps
 * bursts of log lines from being dropped.
 */
#define SEND_RETRIES    5
#define SEND_RETRY_MS   10

K_MSGQ_DEFINE(tx_msgq, BLE_OUT_LINE_MAX, TX_QUEUE_LEN, 4);

static K_THREAD_STACK_DEFINE(tx_stack, TX_STACK_SIZE);
static struct k_thread tx_thread;

static K_MUTEX_DEFINE(conn_lock);
static struct bt_conn *tx_conn;

/* Take a reference so the connection cannot be freed mid-send. */
static struct bt_conn *conn_acquire(void)
{
	struct bt_conn *conn;

	k_mutex_lock(&conn_lock, K_FOREVER);
	conn = (tx_conn != NULL) ? bt_conn_ref(tx_conn) : NULL;
	k_mutex_unlock(&conn_lock);

	return conn;
}

/* Signals that the client is gone, so the radio can be shut down safely. */
static K_SEM_DEFINE(peer_gone, 0, 1);

void ble_out_set_conn(struct bt_conn *conn)
{
	struct bt_conn *old;

	k_mutex_lock(&conn_lock, K_FOREVER);
	old = tx_conn;
	tx_conn = (conn != NULL) ? bt_conn_ref(conn) : NULL;
	k_mutex_unlock(&conn_lock);

	if (old != NULL) {
		bt_conn_unref(old);
	}

	if (conn == NULL) {
		k_sem_give(&peer_gone);
	}
}

static bool peer_connected(void)
{
	struct bt_conn *conn = conn_acquire();

	if (conn == NULL) {
		return false;
	}

	bt_conn_unref(conn);

	return true;
}

static void send_line(struct bt_conn *conn, const char *line, size_t len)
{
	size_t offset = 0;

	while (offset < len) {
		uint32_t mtu = bt_nus_get_mtu(conn);
		uint16_t chunk;
		int ret = -EAGAIN;

		if (mtu == 0U) {
			return;
		}

		chunk = (uint16_t)MIN((size_t)mtu, len - offset);

		for (int attempt = 0; attempt < SEND_RETRIES && ret < 0; attempt++) {
			ret = bt_nus_send(conn, (const uint8_t *)&line[offset], chunk);
			if (ret < 0) {
				k_sleep(K_MSEC(SEND_RETRY_MS));
			}
		}

		if (ret < 0) {
			/* Plain printf here: routing this through ble_log()
			 * would queue more work for the thread that is already
			 * failing to drain.
			 */
			printf("BLE send dropped a line: %d\n", ret);
			return;
		}

		offset += chunk;
	}
}

static void tx_thread_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		char line[BLE_OUT_LINE_MAX];
		struct bt_conn *conn;

		k_msgq_get(&tx_msgq, line, K_FOREVER);
		line[BLE_OUT_LINE_MAX - 1U] = '\0';

		conn = conn_acquire();
		if (conn == NULL) {
			/* Nobody listening; the RTT copy already went out. */
			continue;
		}

		send_line(conn, line, strlen(line));
		bt_conn_unref(conn);
	}
}

int ble_out_init(void)
{
	k_thread_create(&tx_thread, tx_stack, K_THREAD_STACK_SIZEOF(tx_stack),
			tx_thread_fn, NULL, NULL, NULL, TX_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&tx_thread, "ble_tx");

	return 0;
}

int ble_out_line(const char *text)
{
	char line[BLE_OUT_LINE_MAX];
	size_t len = strlen(text);

	/* Leave room for a newline and the terminator. */
	if (len > BLE_OUT_LINE_MAX - 2U) {
		len = BLE_OUT_LINE_MAX - 2U;
	}

	memcpy(line, text, len);

	if (len == 0U || line[len - 1U] != '\n') {
		line[len++] = '\n';
	}
	line[len] = '\0';

	return k_msgq_put(&tx_msgq, line, K_NO_WAIT);
}

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
		sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_NUS_VAL),
};

static bool advertising;
static bool radio_on;

/* How long to wait for the client to actually go away before forcing the
 * controller down anyway.
 */
#define DISCONNECT_TIMEOUT_MS 2000

static int set_advertising(bool enable)
{
	int ret;

	if (enable == advertising) {
		return 0;
	}

	if (enable) {
		ret = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad),
				      sd, ARRAY_SIZE(sd));
	} else {
		ret = bt_le_adv_stop();
	}

	if (ret < 0) {
		printf("Advertising %s failed: %d\n", enable ? "start" : "stop", ret);
		return ret;
	}

	advertising = enable;

	return 0;
}

static void disconnect_peer(void)
{
	struct bt_conn *conn = conn_acquire();

	if (conn == NULL) {
		return;
	}

	(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	bt_conn_unref(conn);
}

int ble_out_radio(bool enable)
{
	int ret;

	if (enable == radio_on) {
		return 0;
	}

	if (enable) {
		ret = bt_enable(NULL);
		if (ret < 0 && ret != -EALREADY) {
			printf("Bluetooth enable failed: %d\n", ret);
			return ret;
		}

		radio_on = true;
		advertising = false;   /* the stack came up fresh */

		return set_advertising(true);
	}

	(void)set_advertising(false);

	/* bt_disable() is not safe with a client still attached, so drop it
	 * and wait for the stack to confirm before tearing the controller down.
	 */
	if (peer_connected()) {
		k_sem_reset(&peer_gone);
		disconnect_peer();

		if (k_sem_take(&peer_gone, K_MSEC(DISCONNECT_TIMEOUT_MS)) != 0) {
			printf("Timed out waiting for disconnect\n");
		}
	}

	ret = bt_disable();
	if (ret < 0) {
		printf("Bluetooth disable failed: %d\n", ret);
		return ret;
	}

	radio_on = false;
	advertising = false;

	return 0;
}

void ble_log(const char *fmt, ...)
{
	/* Reserve space for the "log " prefix, newline and terminator. */
	char body[BLE_OUT_LINE_MAX - 6U];
	char line[BLE_OUT_LINE_MAX];
	va_list args;

	va_start(args, fmt);
	vsnprintf(body, sizeof(body), fmt, args);
	va_end(args);

	/* Always keep the console copy, connected or not. */
	printf("%s\n", body);

	snprintf(line, sizeof(line), "log %s\n", body);
	(void)k_msgq_put(&tx_msgq, line, K_NO_WAIT);
}
