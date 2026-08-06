/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Single outbound path to the connected BLE client. Every line the device
 * emits - status replies, errors and log messages - is queued here and sent
 * by one transmit thread, so bt_nus_send() is never called concurrently.
 *
 * Lines are newline terminated and carry a leading keyword:
 *
 *   status key=value ...   current settings
 *   err <command>          command rejected
 *   log <text>             free-form message (also echoed to the RTT console)
 */

#ifndef BLE_OUT_H_
#define BLE_OUT_H_

#include <zephyr/toolchain.h>
#include <zephyr/bluetooth/conn.h>

/*
 * Sized for the longest status line at maximum field widths, which is about
 * 162 bytes with every period, rate and duration at its upper bound.
 */
#define BLE_OUT_LINE_MAX 192

/* Spawn the transmit thread. */
int ble_out_init(void);

/* Track the client that lines are sent to; pass NULL on disconnect. The
 * connection is referenced internally for as long as it is set.
 */
void ble_out_set_conn(struct bt_conn *conn);

/* Queue one line. A trailing newline is added when missing. Returns 0 on
 * success, or a negative errno if the queue is full.
 */
int ble_out_line(const char *text);

/* Queue a formatted "log ..." line and echo it to the RTT console. Safe to
 * call before a client connects: output still reaches RTT, and the BLE copy
 * is dropped.
 */
__printf_like(1, 2) void ble_log(const char *fmt, ...);

/* Bring the radio up and start advertising, or drop any client, stop
 * advertising and shut the controller down again.
 *
 * Off means bt_disable(): the controller is released, not merely silent. The
 * NUS callbacks and connection callbacks survive across a disable/enable
 * cycle, so nothing needs re-registering.
 */
int ble_out_radio(bool enable);

#endif /* BLE_OUT_H_ */
