/* Shake to find the pointer (A1, Gimbal M17, mango-prompts/A1-shake-to-find.md).
 *
 * A quick back-and-forth shake (shake_detect.c) grows the pointer to
 * cursor_shake_scale times cursor_size in SHAKE_STEPS steps, keeps it big
 * while the shaking goes on, and shrinks it back SHAKE_HOLD_MS after it
 * stops. While big the arrow is shown whatever the app's cursor was; the
 * app's cursor comes back at normal size. Never while the pointer is
 * locked or confined, during a move/resize grab or a drag, while hidden,
 * or in the workspace overview. */
#include "mango/input/cursor_shake.h"
#include "mango/common/server.h"
#include "mango/config/parse.h"
#include "mango/input/pointer.h"
#include "mango/input/shake_detect.h"
#include "mango/manage/monitor.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <math.h>
#include <time.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_xcursor_manager.h>

#define SHAKE_STEPS 6
#define SHAKE_GROW_TICK_MS 25	/* 6 steps: 150 ms */
#define SHAKE_SHRINK_TICK_MS 40 /* 6 steps: 240 ms */
#define SHAKE_HOLD_MS 600

enum shake_state { SHAKE_NORMAL, SHAKE_GROWING, SHAKE_BIG, SHAKE_SHRINKING };

static struct shake_detector detector;
static enum shake_state state = SHAKE_NORMAL;
static int32_t step; /* 0 = normal size … SHAKE_STEPS = full size */
static struct wlr_xcursor_manager *managers[SHAKE_STEPS + 1];
static uint32_t manager_sizes[SHAKE_STEPS + 1];
static struct wl_event_source *timer;
static uint64_t last_shake;

static uint64_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

bool cursor_shake_is_big(void) { return state != SHAKE_NORMAL; }

/* The cursors for step i, loaded at every monitor's scale. */
static struct wlr_xcursor_manager *manager_for(int32_t i) {
	double factor = 1.0 + (config.cursor_shake_scale - 1.0) * i / SHAKE_STEPS;
	uint32_t size = (uint32_t)lround(config.cursor_size * factor);
	if (managers[i] && manager_sizes[i] == size)
		return managers[i];
	if (managers[i])
		wlr_xcursor_manager_destroy(managers[i]);
	managers[i] = wlr_xcursor_manager_create(config.cursor_theme, size);
	manager_sizes[i] = size;
	Monitor *m = NULL;
	wl_list_for_each(m, &server.monitors, link) {
		wlr_xcursor_manager_load(managers[i], m->wlr_output->scale);
	}
	return managers[i];
}

static void show_step(void) {
	if (step <= 0)
		return;
	wlr_cursor_set_xcursor(server.cursor, manager_for(step), "default");
}

static void back_to_normal(bool restore) {
	bool was_big = state != SHAKE_NORMAL;
	state = SHAKE_NORMAL;
	step = 0;
	if (timer)
		wl_event_source_timer_update(timer, 0);
	if (restore && was_big)
		pointer_shake_restore_cursor();
}

static int tick(void *data) {
	(void)data;
	switch (state) {
	case SHAKE_GROWING:
		step++;
		show_step();
		if (step >= SHAKE_STEPS) {
			state = SHAKE_BIG;
			wl_event_source_timer_update(timer, 100);
		} else {
			wl_event_source_timer_update(timer, SHAKE_GROW_TICK_MS);
		}
		break;
	case SHAKE_BIG:
		if (now_ms() - last_shake >= SHAKE_HOLD_MS) {
			state = SHAKE_SHRINKING;
			wl_event_source_timer_update(timer, SHAKE_SHRINK_TICK_MS);
		} else {
			wl_event_source_timer_update(timer, 100);
		}
		break;
	case SHAKE_SHRINKING:
		step--;
		if (step <= 0) {
			back_to_normal(true);
		} else {
			show_step();
			wl_event_source_timer_update(timer, SHAKE_SHRINK_TICK_MS);
		}
		break;
	case SHAKE_NORMAL:
		break;
	}
	return 0;
}

static bool allowed(void) {
	return config.cursor_shake && !server.active_constraint &&
		   server.cursor_mode == CurNormal && !server.seat->drag &&
		   !server.start_drag_window && !server.cursor_hidden &&
		   !workspace_overview_is_active();
}

void cursor_shake_motion(uint32_t time_msec, double dx, double dy) {
	if (!time_msec)
		return;
	if (!allowed()) {
		shake_detect_reset(&detector);
		back_to_normal(true);
		return;
	}
	if (shake_detect_add(&detector, time_msec, dx, dy)) {
		last_shake = now_ms();
		if (state == SHAKE_NORMAL || state == SHAKE_SHRINKING) {
			if (!timer)
				timer = wl_event_loop_add_timer(
					wl_display_get_event_loop(server.display), tick, NULL);
			state = SHAKE_GROWING;
			wl_event_source_timer_update(timer, 1);
		}
	}
	/* The motion may have set another cursor (a client's, a border's):
	 * the big one stays. */
	if (state != SHAKE_NORMAL)
		show_step();
}

void cursor_shake_reset(void) {
	back_to_normal(false);
	shake_detect_reset(&detector);
	for (int32_t i = 0; i <= SHAKE_STEPS; i++) {
		if (managers[i])
			wlr_xcursor_manager_destroy(managers[i]);
		managers[i] = NULL;
		manager_sizes[i] = 0;
	}
}
