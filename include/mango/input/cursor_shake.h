/* Shake to find the pointer (A1, Gimbal M17): a quick shake grows the
 * pointer for a moment. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* After each pointer motion: detection, and keeping the big pointer shown
 * over whatever the motion set. */
void cursor_shake_motion(uint32_t time_msec, double dx, double dy);
/* The pointer is grown or growing or shrinking: apps' cursor requests are
 * remembered, not shown. */
bool cursor_shake_is_big(void);
/* The cursor theme or size changed (config reload): back to normal, the big
 * cursors dropped. */
void cursor_shake_reset(void);
