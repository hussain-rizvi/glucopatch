/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Session gating. The device sits idle with everything off until the button
 * on P0.19 is held down for three seconds. A session then runs for five
 * minutes with the PWM groups cycling, the enable pin high, the status LED
 * blinking, the analog input streaming and BLE advertising, after which
 * everything goes back off.
 *
 * Holding the button for five seconds during a session cancels it early. The
 * button must be released after the session starts before that hold counts,
 * so the starting press cannot roll straight into a cancel.
 */

#ifndef SESSION_H_
#define SESSION_H_

#include <stdbool.h>
#include <stdint.h>

/* Power-on defaults; both are adjustable at runtime over BLE. */
#define SESSION_HOLD_MS_DEFAULT   3000U     /* button hold needed to start */
#define SESSION_LENGTH_MS_DEFAULT 300000U   /* 5 minutes */

#define SESSION_HOLD_MS_MIN   100U
#define SESSION_HOLD_MS_MAX   30000U
#define SESSION_LENGTH_MS_MIN 1000U
#define SESSION_LENGTH_MS_MAX 3600000U      /* 1 hour */

/* Configure the button, enable pin and LED, then start the session thread.
 * All outputs are left off.
 */
int session_init(void);

bool session_is_active(void);

/* Seconds left in the running session, or 0 when idle. */
uint32_t session_remaining_s(void);

/* Hold time needed to start a session. Takes effect on the next start. */
int session_set_hold_ms(uint32_t ms);
uint32_t session_get_hold_ms(void);

/* Session duration. Changing this while a session runs re-times it against
 * the elapsed time, so shortening it below the elapsed time ends it now.
 */
int session_set_length_ms(uint32_t ms);
uint32_t session_get_length_ms(void);

#endif /* SESSION_H_ */
