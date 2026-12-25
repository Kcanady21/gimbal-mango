#include "mango/input/pointer.h"
#include "mango/animation/client.h"
#include "mango/common/input-event-codes.h"
#include "mango/common/log.h"
#include "mango/common/scene_node.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/draw/tag-preview.h"
#include "mango/draw/window-menu.h"
#include "mango/input/cursor_shake.h"
#include "mango/input/device.h"
#include "mango/input/keyboard.h"
#include "mango/input/seat.h"
#include "mango/input/trackpad.h"
#include "mango/ipc/ipc.h"
#include "mango/layout/arrange.h"
#include "mango/layout/layout.h"
#include "mango/layout/traditional.h"
#include "mango/manage/client.h"
#include "mango/manage/drag_drop.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include "mango/manage/tab.h"
#include "mango/overview/overview.h"
#include "mango/switcher/switcher.h"
#include "mango/workspace_overview/workspace_overview.h"
#include <math.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_pointer_gestures_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#ifdef XWAYLAND
#include <wlr/xwayland.h>
#endif
#include <wlr/util/edges.h>
#include <wlr/util/region.h>
#include <wlr/xcursor.h>

static struct LastCursor last_cursor;
static bool wsov_direct_layer_pointer_pressed;

static bool pointer_wsov_direct_layer_at(double x, double y,
										 struct wlr_surface **surface,
										 double *sx, double *sy) {
	LayerSurface *layer = NULL;
	struct wlr_surface *hit_surface = NULL;
	double hit_x = 0, hit_y = 0;

	if (!workspace_overview_is_active())
		return false;

	node_at_point(x, y, &hit_surface, NULL, &layer, NULL, &hit_x, &hit_y);
	if (!layer || !hit_surface ||
		!workspace_overview_is_active_on(layer->mon) ||
		layer->layer_surface->current.layer < ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
		return false;
	}

	if (surface)
		*surface = hit_surface;
	if (sx)
		*sx = hit_x;
	if (sy)
		*sy = hit_y;
	return true;
}

static double pointer_surface_scale(Client *c) {
#ifdef XWAYLAND
	if (c && client_is_x11(c) && config.xwayland_ignore_scale &&
		c->xwayland_scale > 0.f) {
		return c->xwayland_scale;
	}
#endif
	return 1.0;
}

static void
pointer_constraint_sync_region(struct wlr_pointer_constraint_v1 *constraint) {
	if (!constraint) {
		return;
	}
	if (pixman_region32_not_empty(&constraint->current.region)) {
		pixman_region32_intersect(&constraint->region,
								  &constraint->surface->input_region,
								  &constraint->current.region);
	} else {
		pixman_region32_copy(&constraint->region,
							 &constraint->surface->input_region);
	}
}

static void pointer_region_closest_point(pixman_region32_t *region, double x,
										 double y, double *cx, double *cy) {
	int nrects = 0;
	pixman_box32_t *rects = pixman_region32_rectangles(region, &nrects);
	double best_dist = 0;

	*cx = x;
	*cy = y;
	for (int i = 0; i < nrects; i++) {
		double px = MANGO_MIN(MANGO_MAX(x, rects[i].x1), rects[i].x2 - 1);
		double py = MANGO_MIN(MANGO_MAX(y, rects[i].y1), rects[i].y2 - 1);
		double dist = (px - x) * (px - x) + (py - y) * (py - y);
		if (i == 0 || dist < best_dist) {
			best_dist = dist;
			*cx = px;
			*cy = py;
		}
	}
}

static struct wlr_box pointer_client_warp_box(Client *c) {
	struct wlr_box box = c->animation.current;
	if (box.width <= 0 || box.height <= 0 || box.x < c->geom.x ||
		box.y < c->geom.y || box.x + box.width > c->geom.x + c->geom.width ||
		box.y + box.height > c->geom.y + c->geom.height) {
		box = c->geom;
	}
	return box;
}

static bool
pointer_constraint_hint_position(struct wlr_pointer_constraint_v1 *constraint,
								 Client *c, double *lx, double *ly) {
	if (!c || !constraint || !constraint->current.cursor_hint.enabled) {
		return false;
	}

	struct wlr_box box = pointer_client_warp_box(c);
	double scale = pointer_surface_scale(c);
	double x = box.x + c->bw + constraint->current.cursor_hint.x / scale;
	double y = box.y + c->bw + constraint->current.cursor_hint.y / scale;
	if (!wlr_box_contains_point(&c->geom, x, y)) {
		return false;
	}
	if (c->mon) {
		wlr_box_closest_point(&c->mon->m, x, y, &x, &y);
	}
	*lx = x;
	*ly = y;
	return true;
}

static bool pointer_locked_constraint_applies(
	Client *c, struct wlr_pointer_constraint_v1 *constraint) {
	if (!c || pixman_region32_empty(&constraint->region)) {
		return true;
	}

	double scale = pointer_surface_scale(c);
	struct wlr_box box = pointer_client_warp_box(c);
	double sx = (server.cursor->x - box.x - c->bw) * scale;
	double sy = (server.cursor->y - box.y - c->bw) * scale;
	return pixman_region32_contains_point(&constraint->region, floor(sx),
										  floor(sy), NULL);
}

static bool pointer_locked_applied = false;

static bool pointer_hint_applied = false;
static double pointer_hint_x = 0, pointer_hint_y = 0;

static void
pointer_follow_constraint_hint(struct wlr_pointer_constraint_v1 *constraint,
							   Client *c) {
	double lx, ly;
	if (!pointer_constraint_hint_position(constraint, c, &lx, &ly)) {
		return;
	}
	if (pointer_hint_applied && pointer_hint_x == lx && pointer_hint_y == ly) {
		return;
	}
	pointer_hint_applied = true;
	pointer_hint_x = lx;
	pointer_hint_y = ly;
	wlr_cursor_warp(server.cursor, NULL, lx, ly);
	mango_seat_pointer_warp(constraint->seat, constraint->current.cursor_hint.x,
							constraint->current.cursor_hint.y);
}

static bool pointer_cursor_outside_client(Client *c) {
	struct wlr_box box = pointer_client_warp_box(c);
	return server.cursor->x < box.x || server.cursor->y < box.y ||
		   server.cursor->x >= box.x + box.width ||
		   server.cursor->y >= box.y + box.height;
}

static bool pointer_node_enabled(struct wlr_scene_node *node) {
	for (; node; node = node->parent ? &node->parent->node : NULL) {
		if (!node->enabled) {
			return false;
		}
	}
	return true;
}

static bool pointer_client_visible(Client *c) {
	return c && c->mon && !c->mon->isoverview &&
		   !mango_overview_blocks_client_input_on(c->mon) &&
		   client_surface(c)->mapped && VISIBLEON(c, c->mon);
}

static Client *confine_pointer_last = NULL;

#define CONFINE_POINTER_MARGIN 5

static Client *pointer_confine_rule_client(void) {
	Client *c = NULL;
	struct wlr_surface *keyboard_focus =
		server.seat->keyboard_state.focused_surface;

	if (keyboard_focus) {
		toplevel_from_wlr_surface(keyboard_focus, &c, NULL);
	}
	if (!keyboard_focus && !c && server.selected_monitor) {
		c = server.selected_monitor->sel;
	}

	if (!c || !c->confine_pointer || !client_surface(c)->mapped || !c->mon ||
		c->mon->isoverview || mango_overview_blocks_client_input_on(c->mon) ||
		c->isminimized || !VISIBLEON(c, c->mon) ||
		!pointer_node_enabled(&c->scene->node)) {
		return NULL;
	}
	return c;
}

void pointer_check_confine_client(void) {
	Client *c = pointer_confine_rule_client();

	if (c && c != confine_pointer_last && pointer_cursor_outside_client(c)) {
		struct wlr_box box = pointer_client_warp_box(c);
		wlr_cursor_warp(server.cursor, NULL, box.x + box.width / 2.0,
						box.y + box.height / 2.0);
	}
	confine_pointer_last = c;
}

void pointer_client_destroyed(Client *c) {
	if (confine_pointer_last == c) {
		confine_pointer_last = NULL;
	}
}

void pointer_client_replaced(Client *old, Client *new) {
	if (!old || !new || old == new)
		return;

	if (server.grab_client == old)
		server.grab_client = new;

	if (server.drop_client == old) {
		bool draw = old->enable_drop_area_draw;
		old->enable_drop_area_draw = false;
		new->enable_drop_area_draw = draw;
		server.drop_client = new;
	}

	if (server.group_bar_drag_client == old)
		server.group_bar_drag_client = new;

	if (server.group_bar_hover && server.group_bar_hover == old->group_bar) {
		mango_bar_decoration_set_close_hover(server.group_bar_hover, false);
		server.group_bar_hover = NULL;
	}
}

static bool pointer_constraint_surface_visible(
	struct wlr_pointer_constraint_v1 *constraint) {
	Client *c = NULL;
	LayerSurface *l = NULL;

	toplevel_from_wlr_surface(constraint->surface, &c, &l);
	if (c) {
		return pointer_client_visible(c);
	}
	if (l && l->scene) {
		return pointer_node_enabled(&l->scene->node);
	}
	return false;
}

static bool pointer_surface_roots_match(struct wlr_surface *a,
										struct wlr_surface *b) {
	return a && b &&
		   wlr_surface_get_root_surface(a) == wlr_surface_get_root_surface(b);
}

static bool pointer_layer_has_keyboard_focus(void) {
	struct wlr_surface *focus = server.seat->keyboard_state.focused_surface;
	LayerSurface *layer = NULL;
	return focus &&
		   toplevel_from_wlr_surface(focus, NULL, &layer) == LayerShell &&
		   layer;
}

static bool pointer_constraint_activation_allowed(
	struct wlr_pointer_constraint_v1 *constraint,
	struct wlr_surface *pointer_surface) {
	/*
	 * A constraint belongs to the surface the pointer is actually on, not to
	 * selected_monitor->sel. Toplevel locks also stop while a layer-shell
	 * surface owns keyboard focus.
	 */
	if (!constraint ||
		!pointer_surface_roots_match(constraint->surface, pointer_surface) ||
		!pointer_constraint_surface_visible(constraint))
		return false;

	Client *c = NULL;
	toplevel_from_wlr_surface(constraint->surface, &c, NULL);
	return !(c && pointer_layer_has_keyboard_focus());
}

static void pointer_deactivate_active_constraint(void) {
	if (!server.active_constraint)
		return;
	wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	server.active_constraint = NULL;
	pointer_locked_applied = false;
	pointer_hint_applied = false;
}

static void pointer_sync_active_constraint_at(double x, double y) {
	if (!server.active_constraint)
		return;

	/* Resolve the new target before a locked constraint can consume motion. */
	struct wlr_surface *surface = NULL;
	node_at_point(x, y, &surface, NULL, NULL, NULL, NULL, NULL);
	if (!pointer_constraint_activation_allowed(server.active_constraint,
											   surface))
		pointer_deactivate_active_constraint();
}

static void
pointer_warp_into_constraint(struct wlr_pointer_constraint_v1 *constraint,
							 Client *c) {
	if (!c || !c->mon || c->mon->isoverview ||
		!pointer_constraint_surface_visible(constraint)) {
		return;
	}

	double lx, ly;
	if (pointer_constraint_hint_position(constraint, c, &lx, &ly) &&
		pointer_cursor_outside_client(c)) {

		wlr_cursor_warp(server.cursor, NULL, lx, ly);
		return;
	}

	double scale = pointer_surface_scale(c);
	pixman_region32_t *region = &constraint->region;
	struct wlr_box box = pointer_client_warp_box(c);
	double sx = (server.cursor->x - box.x - c->bw) * scale;
	double sy = (server.cursor->y - box.y - c->bw) * scale;
	if (pixman_region32_empty(region) ||
		pixman_region32_contains_point(region, floor(sx), floor(sy), NULL)) {
		return;
	}

	double cx, cy;
	pointer_region_closest_point(region, sx, sy, &cx, &cy);

	wlr_cursor_warp(server.cursor, NULL, box.x + c->bw + cx / scale,
					box.y + c->bw + cy / scale);
}

static Client *
pointer_confine_client(struct wlr_pointer_constraint_v1 **constraint_out) {
	struct wlr_pointer_constraint_v1 *constraint = server.active_constraint;
	Client *c = NULL;

	if (constraint) {
		toplevel_from_wlr_surface(constraint->surface, &c, NULL);
		if (pointer_constraint_activation_allowed(
				constraint, server.seat->pointer_state.focused_surface)) {
			*constraint_out = constraint;
			return c;
		}

		pointer_deactivate_active_constraint();
		*constraint_out = NULL;
		return NULL;
	}

	*constraint_out = NULL;
	return NULL;
}

void toggle_hotarea(int32_t x_root, int32_t y_root) {
	// Computes the hot-area coordinates in the lower-left corner; supports
	// multiple monitors.
	Arg arg = {0};

	// At startup selected_monitor may be NULL while the mouse is already in the
	// hot area, so this must be checked to avoid a crash.
	if (!server.selected_monitor)
		return;

	if (server.grab_client)
		return;

	if (config.hotarea_disable_on_fullscreen == 1) {
		Client *focused = server.selected_monitor->sel;
		if (focused && focused->isfullscreen &&
			VISIBLEON(focused, server.selected_monitor)) {
			server.selected_monitor->is_in_hotarea = 0;
			return;
		}
	}

	// Computes different hot-area coordinates for each hot corner.
	int32_t hx, hy;

	switch (config.hotarea_corner) {
	case BOTTOM_RIGHT: // Bottom-right corner
		hx = server.selected_monitor->m.x + server.selected_monitor->m.width -
			 config.hotarea_size;
		hy = server.selected_monitor->m.y + server.selected_monitor->m.height -
			 config.hotarea_size;
		break;
	case TOP_LEFT: // Top-left corner
		hx = server.selected_monitor->m.x + config.hotarea_size;
		hy = server.selected_monitor->m.y + config.hotarea_size;
		break;
	case TOP_RIGHT: // Top-right corner
		hx = server.selected_monitor->m.x + server.selected_monitor->m.width -
			 config.hotarea_size;
		hy = server.selected_monitor->m.y + config.hotarea_size;
		break;
	case BOTTOM_LEFT: // Bottom-left corner (default)
	default:
		hx = server.selected_monitor->m.x + config.hotarea_size;
		hy = server.selected_monitor->m.y + server.selected_monitor->m.height -
			 config.hotarea_size;
		break;
	}

	// Checks whether the pointer is inside the hot area.
	int in_hotarea = 0;

	switch (config.hotarea_corner) {
	case BOTTOM_RIGHT: // Bottom-right corner
		in_hotarea = (y_root > hy && x_root > hx &&
					  x_root <= (server.selected_monitor->m.x +
								 server.selected_monitor->m.width) &&
					  y_root <= (server.selected_monitor->m.y +
								 server.selected_monitor->m.height));
		break;
	case TOP_LEFT: // Top-left corner
		in_hotarea = (y_root < hy && x_root < hx &&
					  x_root >= server.selected_monitor->m.x &&
					  y_root >= server.selected_monitor->m.y);
		break;
	case TOP_RIGHT: // Top-right corner
		in_hotarea = (y_root < hy && x_root > hx &&
					  x_root <= (server.selected_monitor->m.x +
								 server.selected_monitor->m.width) &&
					  y_root >= server.selected_monitor->m.y);
		break;
	case BOTTOM_LEFT: // Bottom-left corner (default)
	default:
		in_hotarea = (y_root > hy && x_root < hx &&
					  x_root >= server.selected_monitor->m.x &&
					  y_root <= (server.selected_monitor->m.y +
								 server.selected_monitor->m.height));
		break;
	}

	if (config.enable_hotarea == 1 &&
		server.selected_monitor->is_in_hotarea == 0 && in_hotarea) {
		/* Hot-area entry: uses the normal grid layout. */
		server.selected_monitor->ov_normal_mode = 1;
		toggle_overview(&arg);
		server.selected_monitor->is_in_hotarea = 1;
	} else if (config.enable_hotarea == 1 &&
			   server.selected_monitor->is_in_hotarea == 1 && !in_hotarea) {
		server.selected_monitor->is_in_hotarea = 0;
	}
}

static bool handle_axis_bindings(struct wlr_pointer_axis_event *event,
								 uint32_t mods, uint32_t adir) {
	if (server.session_locked)
		return false;

	AxisBinding *a;
	int32_t ji;

	for (ji = 0; ji < config.axis_bindings_count; ji++) {
		a = &config.axis_bindings[ji];
		if ((a->iscommonmode ||
			 (a->isdefaultmode && server.key_mode.isdefault) ||
			 (strcmp(server.key_mode.mode, a->mode) == 0)) &&
			CLEANMASK(mods) == CLEANMASK(a->mod) && // Same modifier set
			(a->dir == ALLDIR || adir == a->dir) &&
			a->func) { // Wheel direction matches and a handler exists
			keyboard_cancel_pending_release_bind();
			if (event->time_msec - server.axis_apply_time >
					config.axis_bind_apply_timeout ||
				server.axis_apply_dir * event->delta < 0) {
				a->func(&a->arg);
				server.axis_apply_time = event->time_msec;
				server.axis_apply_dir = event->delta > 0 ? 1 : -1;
			} else {
				server.axis_apply_dir = event->delta > 0 ? 1 : -1;
				server.axis_apply_time = event->time_msec;
			}
			return true;
		}
	}

	return false;
}

void // Mouse scroll wheel event
handle_cursor_axis(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an axis event,
	 * for example when you move the scroll wheel. */
	struct wlr_pointer_axis_event *event = data;
	ipc_notify_device_event(&event->pointer->base);
	uint32_t mods;
	uint32_t adir;
	double target_scroll_factor;
	bool is_trackpad;
	// IDLE_NOTIFY_ACTIVITY;
	pointer_cursor_activity();
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}

	is_trackpad = pointer_is_trackpad(event->pointer);
	mods = keyboard_hard_modifiers();
	if (!server.session_locked && CLEANMASK(mods) == 0 &&
		workspace_overview_handle_axis(event)) {
		return;
	}

	if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL)
		adir = event->delta > 0 ? AxisDown : AxisUp;
	else
		adir = event->delta > 0 ? AxisRight : AxisLeft;

	if (!is_trackpad) {
		if (handle_axis_bindings(event, mods, adir))
			return;
	} else if (pointer_process_trackpad_axis(event)) {
		return;
	}

	target_scroll_factor =
		is_trackpad ? config.trackpad_scroll_factor : config.axis_scroll_factor;

	mango_seat_pointer_notify_axis(
		server.seat, // Forwards the scroll event to the focused client (the
					 // window).
		event->time_msec, event->orientation,
		event->delta * target_scroll_factor,
		roundf(event->delta_discrete * target_scroll_factor), event->source,
		event->relative_direction);
}

void // Mouse button event
handle_cursor_button(struct wl_listener *listener, void *data) {
	struct wlr_pointer_button_event *event = data;

	ipc_notify_device_event(&event->pointer->base);

	if (!pointer_process_button_press(event))
		mango_seat_pointer_notify_button(server.seat, event->time_msec,
										 event->button, event->state);
}

void handle_last_cursor_surface_destroy(struct wl_listener *listener,
										void *data) {
	last_cursor.surface = NULL;
	wl_list_remove(&listener->link);
}

void handle_request_set_cursor_shape(struct wl_listener *listener, void *data) {
	struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return;
	/* This can be sent by any client, so we check to make sure this one is
	 * actually has pointer focus first. If so, we can tell the cursor to
	 * use the provided cursor shape. */
	if (event->seat_client == server.seat->pointer_state.focused_client) {
		/* Remove surface destroy listener if active */
		if (last_cursor.surface &&
			server.last_cursor_surface_destroy_listener.link.prev != NULL)
			wl_list_remove(&server.last_cursor_surface_destroy_listener.link);

		last_cursor.shape = event->shape;
		last_cursor.surface = NULL;
		last_cursor.valid = true;
		/* While the resize strip owns the cursor keep showing it; the
		 * remembered shape is put back when the strip is left. */
		if (!server.cursor_hidden && !server.hover_resize_edge &&
			!cursor_shake_is_big())
			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   wlr_cursor_shape_v1_name(event->shape));
	}
}
void pointer_set_accel(struct libinput_device *device, bool natural_scrolling,
					   uint32_t mouse_accel_profile, double mouse_accel_speed) {
	libinput_device_config_scroll_set_natural_scroll_enabled(device,
															 natural_scrolling);
	if (mouse_accel_profile &&
		libinput_device_config_accel_is_available(device)) {
		libinput_device_config_accel_set_profile(device, mouse_accel_profile);
		libinput_device_config_accel_set_speed(device, mouse_accel_speed);
	} else {
		// profile cannot be directly applied to 0, need to set to 1 first
		libinput_device_config_accel_set_profile(device, 1);
		libinput_device_config_accel_set_profile(device, 0);
		libinput_device_config_accel_set_speed(device, 0);
	}
}

void configure_pointer(struct wlr_input_device *wlr_device,
					   struct libinput_device *device) {
	ConfigDeviceRule *rule = find_device_rule(wlr_device);
	bool is_trackpad = libinput_device_config_tap_get_finger_count(device) > 0;

	/*
	 * devicerule takes priority; falls back to the global config when unset
	 * (trackpad_* for trackpads, mouse_* for mice).
	 */
	int32_t tap_to_click = rule && rule->tap_to_click != -1
							   ? rule->tap_to_click
							   : config.tap_to_click;
	int32_t tap_and_drag = rule && rule->tap_and_drag != -1
							   ? rule->tap_and_drag
							   : config.tap_and_drag;
	int32_t drag_lock =
		rule && rule->drag_lock != -1 ? rule->drag_lock : config.drag_lock;
	uint32_t button_map = rule && rule->button_map != UINT32_MAX
							  ? rule->button_map
							  : config.button_map;
	int32_t natural_scrolling =
		rule && rule->natural_scrolling != -1
			? rule->natural_scrolling
			: (is_trackpad ? config.trackpad_natural_scrolling
						   : config.mouse_natural_scrolling);
	uint32_t accel_profile = rule && rule->accel_profile != -1
								 ? (uint32_t)rule->accel_profile
								 : (is_trackpad ? config.trackpad_accel_profile
												: config.mouse_accel_profile);
	double accel_speed = rule && !isnan(rule->accel_speed)
							 ? rule->accel_speed
							 : (is_trackpad ? config.trackpad_accel_speed
											: config.mouse_accel_speed);
	int32_t disable_while_typing = rule && rule->disable_while_typing != -1
									   ? rule->disable_while_typing
									   : config.trackpad_disable_while_typing;
	int32_t left_handed = rule && rule->left_handed != -1 ? rule->left_handed
						  : is_trackpad ? config.trackpad_left_handed
										: config.mouse_left_handed;
	int32_t middle_button_emulation =
		rule && rule->middle_button_emulation != -1
			? rule->middle_button_emulation
		: is_trackpad ? config.trackpad_middle_button_emulation
					  : config.mouse_middle_button_emulation;
	uint32_t scroll_method = rule && rule->scroll_method != UINT32_MAX
								 ? rule->scroll_method
							 : is_trackpad ? config.trackpad_scroll_method
										   : config.mouse_scroll_method;
	uint32_t scroll_button = rule && rule->scroll_button != UINT32_MAX
								 ? rule->scroll_button
							 : is_trackpad ? config.trackpad_scroll_button
										   : config.mouse_scroll_button;
	uint32_t click_method = rule && rule->click_method != UINT32_MAX
								? rule->click_method
							: is_trackpad ? config.trackpad_click_method
										  : config.mouse_click_method;
	uint32_t send_events_mode = rule && rule->send_events_mode != UINT32_MAX
									? rule->send_events_mode
								: is_trackpad ? config.trackpad_send_events_mode
											  : config.mouse_send_events_mode;

	if (libinput_device_config_tap_get_finger_count(device)) {
		libinput_device_config_tap_set_enabled(device, tap_to_click);
		libinput_device_config_tap_set_drag_enabled(device, tap_and_drag);
		libinput_device_config_tap_set_drag_lock_enabled(device, drag_lock);
		libinput_device_config_tap_set_button_map(device, button_map);
	}
	pointer_set_accel(device, natural_scrolling, accel_profile, accel_speed);

	if (libinput_device_config_dwt_is_available(device))
		libinput_device_config_dwt_set_enabled(device, disable_while_typing);

	if (libinput_device_config_left_handed_is_available(device))
		libinput_device_config_left_handed_set(device, left_handed);

	if (libinput_device_config_middle_emulation_is_available(device))
		libinput_device_config_middle_emulation_set_enabled(
			device, middle_button_emulation);

	if (libinput_device_config_scroll_get_methods(device) !=
		LIBINPUT_CONFIG_SCROLL_NO_SCROLL)
		libinput_device_config_scroll_set_method(device, scroll_method);
	if (libinput_device_config_scroll_get_methods(device) ==
		LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN)
		libinput_device_config_scroll_set_button(device, scroll_button);

	if (libinput_device_config_click_get_methods(device) !=
		LIBINPUT_CONFIG_CLICK_METHOD_NONE)
		libinput_device_config_click_set_method(device, click_method);

	if (libinput_device_config_send_events_get_modes(device))
		libinput_device_config_send_events_set_mode(device, send_events_mode);
}

void pointer_create(struct wlr_pointer *pointer) {
	struct libinput_device *device = NULL;

	if (wlr_input_device_is_libinput(&pointer->base) &&
		(device = wlr_libinput_get_device_handle(&pointer->base))) {

		configure_pointer(&pointer->base, device);

		InputDevice *input_dev = calloc(1, sizeof(InputDevice));
		input_dev->wlr_device = &pointer->base;
		input_dev->libinput_device = device;

		input_dev->destroy_listener.notify = handle_input_device_destroy;
		wl_signal_add(&pointer->base.events.destroy,
					  &input_dev->destroy_listener);

		wl_list_insert(&server.input_devices, &input_dev->link);
	}
	wlr_cursor_attach_input_device(server.cursor, &pointer->base);
}

void handle_pointer_constraint_commit(struct wl_listener *listener,
									  void *data) {
	PointerConstraint *pointer_constraint =
		wl_container_of(listener, pointer_constraint, commit);
	struct wlr_pointer_constraint_v1 *constraint =
		pointer_constraint->constraint;
	Client *c = NULL;

	if (server.active_constraint != constraint) {
		return;
	}

	pointer_constraint_sync_region(constraint);
	toplevel_from_wlr_surface(constraint->surface, &c, NULL);
	if (c && mango_overview_blocks_client_input_on(c->mon)) {
		pointer_deactivate_constraints_for_monitor(c->mon);
		return;
	}
	if (!pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		pointer_deactivate_active_constraint();
		return;
	}
	pointer_warp_into_constraint(constraint, c);
	if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
		pointer_follow_constraint_hint(constraint, c);
	}
}

void handle_new_pointer_constraint(struct wl_listener *listener, void *data) {
	struct wlr_pointer_constraint_v1 *constraint = data;
	PointerConstraint *pointer_constraint =
		ecalloc(1, sizeof(*pointer_constraint));
	pointer_constraint->constraint = constraint;
	LISTEN(&pointer_constraint->constraint->events.destroy,
		   &pointer_constraint->destroy, handle_pointer_constraint_destroy);
	LISTEN(&constraint->surface->events.commit, &pointer_constraint->commit,
		   handle_pointer_constraint_commit);

	bool pointer_match = pointer_surface_roots_match(
		constraint->surface, server.seat->pointer_state.focused_surface);
	if (pointer_match &&
		pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		pointer_constrain_cursor(constraint);
	}
}

void pointer_constrain_cursor(struct wlr_pointer_constraint_v1 *constraint) {
	if (constraint &&
		!pointer_constraint_activation_allowed(
			constraint, server.seat->pointer_state.focused_surface)) {
		if (server.active_constraint == constraint)
			pointer_deactivate_active_constraint();
		return;
	}
	if (server.active_constraint == constraint)
		return;

	pointer_locked_applied = false;
	pointer_hint_applied = false;

	Client *old_client = NULL, *new_client = NULL;
	if (server.active_constraint) {
		toplevel_from_wlr_surface(server.active_constraint->surface,
								  &old_client, NULL);
	}
	if (constraint) {
		toplevel_from_wlr_surface(constraint->surface, &new_client, NULL);
	}

	if (server.active_constraint) {
		if (constraint == NULL) {
			pointer_warp_to_constraint_hint();
		}
		wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	}

	server.active_constraint = constraint;

	if (constraint) {
		pointer_constraint_sync_region(constraint);
		wlr_pointer_constraint_v1_send_activated(constraint);

		Client *c = NULL;
		toplevel_from_wlr_surface(constraint->surface, &c, NULL);

		pointer_warp_into_constraint(constraint, c);
	}
}

void pointer_deactivate_constraints_for_monitor(Monitor *m) {
	if (!m || !server.active_constraint)
		return;

	Client *c = NULL;
	LayerSurface *layer = NULL;
	toplevel_from_wlr_surface(server.active_constraint->surface, &c, &layer);
	Monitor *constraint_mon = c ? c->mon : layer ? layer->mon : NULL;
	if (constraint_mon != m)
		return;

	wlr_pointer_constraint_v1_send_deactivated(server.active_constraint);
	server.active_constraint = NULL;
	pointer_locked_applied = false;
	pointer_hint_applied = false;
}

void handle_cursor_frame(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an frame
	 * event. Frame events are sent after regular pointer events to group
	 * multiple events together. For instance, two axis events may happen at
	 * the same time, in which case a frame event won't be sent in between.
	 */
	/* Notify the client with pointer focus of the frame event. */
	mango_seat_pointer_notify_frame(server.seat);
}

void pointer_warp_to_constraint_hint(void) {
	Client *c = NULL;

	toplevel_from_wlr_surface(server.active_constraint->surface, &c, NULL);
	double lx, ly;
	if (pointer_constraint_hint_position(server.active_constraint, c, &lx,
										 &ly)) {
		wlr_cursor_warp(server.cursor, NULL, lx, ly);
		mango_seat_pointer_warp(
			server.active_constraint->seat,
			server.active_constraint->current.cursor_hint.x,
			server.active_constraint->current.cursor_hint.y);
	}
}

void handle_drag_icon_destroy(struct wl_listener *listener, void *data) {
	/* Focus enter isn't sent during drag, so refocus the focused node. */
	client_focus(client_focus_top(server.selected_monitor),
				 (FocusOpts){.lift = true});
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	wl_list_remove(&listener->link);
	free(listener);
}

void handle_pointer_constraint_destroy(struct wl_listener *listener,
									   void *data) {
	PointerConstraint *pointer_constraint =
		wl_container_of(listener, pointer_constraint, destroy);

	Client *c = NULL;
	toplevel_from_wlr_surface(pointer_constraint->constraint->surface, &c,
							  NULL);

	if (server.active_constraint == pointer_constraint->constraint) {
		pointer_warp_to_constraint_hint();
		server.active_constraint = NULL;
		pointer_locked_applied = false;
		pointer_hint_applied = false;
	}

	wl_list_remove(&pointer_constraint->destroy.link);
	wl_list_remove(&pointer_constraint->commit.link);
	free(pointer_constraint);
}

void handle_cursor_motion_absolute(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits an
	 * _absolute_ motion event, from 0..1 on each axis. This happens, for
	 * example, when wlroots is running under a Wayland window rather than
	 * KMS+DRM, and you move the mouse over the window. You could enter the
	 * window from any edge, so we have to warp the mouse there. There is
	 * also some hardware which emits these events. */
	struct wlr_pointer_motion_absolute_event *event = data;
	double lx, ly, dx, dy;

	ipc_notify_device_event(&event->pointer->base);

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}
	if (!event->time_msec) /* this is 0 with virtual pointer */
		wlr_cursor_warp_absolute(server.cursor, &event->pointer->base, event->x,
								 event->y);

	wlr_cursor_absolute_to_layout_coords(server.cursor, &event->pointer->base,
										 event->x, event->y, &lx, &ly);
	dx = lx - server.cursor->x;
	dy = ly - server.cursor->y;
	pointer_process_motion(event->time_msec, &event->pointer->base, dx, dy, dx,
						   dy);
	tag_preview_pointer_motion(); /* Gimbal (O4a) */
	cursor_shake_motion(event->time_msec, dx, dy);
}

static int32_t client_resize_grab(Client *c) {
	if (config.border_resize_size > 0)
		return config.border_resize_size;
	return (int32_t)c->bw;
}

/* Returns the subset of `cand` edges of `c` that face another tiled window on
 * the same monitor. Tiled layouts pack windows flush against their neighbours
 * (separated only by the inner gap), so an edge is shared exactly when a tiled
 * window lies on that side of `c` and overlaps it on the perpendicular axis.
 * The neighbour's box is compared as-is, no gap/decoration knowledge needed. */
static uint32_t tiled_shared_edges(Client *c, uint32_t cand) {
	const struct wlr_box *a = &c->geom;
	uint32_t shared = 0;
	Client *o = NULL;

	wl_list_for_each(o, &server.clients, link) {
		if (o == c || o->mon != c->mon || !VISIBLEON(o, o->mon) || !ISTILED(o))
			continue;

		const struct wlr_box *b = &o->geom;
		bool voverlap = a->y < b->y + b->height && b->y < a->y + a->height;
		bool hoverlap = a->x < b->x + b->width && b->x < a->x + a->width;

		if ((cand & WLR_EDGE_LEFT) && !(shared & WLR_EDGE_LEFT) && voverlap &&
			b->x + b->width <= a->x)
			shared |= WLR_EDGE_LEFT;
		if ((cand & WLR_EDGE_RIGHT) && !(shared & WLR_EDGE_RIGHT) && voverlap &&
			b->x >= a->x + a->width)
			shared |= WLR_EDGE_RIGHT;
		if ((cand & WLR_EDGE_TOP) && !(shared & WLR_EDGE_TOP) && hoverlap &&
			b->y + b->height <= a->y)
			shared |= WLR_EDGE_TOP;
		if ((cand & WLR_EDGE_BOTTOM) && !(shared & WLR_EDGE_BOTTOM) &&
			hoverlap && b->y >= a->y + a->height)
			shared |= WLR_EDGE_BOTTOM;

		if ((shared & cand) == cand)
			break;
	}
	return shared;
}

/* True when (x, y) is on c's border strip (the area outside its content but
 * inside its frame), where a right-click opens the window menu. */
static bool pointer_on_client_border(Client *c, double x, double y) {
	if (!c || !c->scene || !c->scene->node.enabled || c->bw <= 0)
		return false;
	if (client_is_unmanaged(c) || ISFULLSCREEN(c))
		return false;
	if (!c->mon || c->mon->isoverview || !VISIBLEON(c, c->mon))
		return false;

	const struct wlr_box *g = &c->geom;
	if (x < g->x || x >= g->x + g->width || y < g->y || y >= g->y + g->height)
		return false;

	int32_t t = MANGO_MAX((int32_t)c->bw, client_resize_grab(c));
	return x < g->x + t || x >= g->x + g->width - t || y < g->y + t ||
		   y >= g->y + g->height - t;
}

static uint32_t client_resize_edge_at(Client *c, struct wlr_surface *surface,
									  double x, double y) {
	if (!c || !c->scene || !c->scene->node.enabled)
		return 0;
	if (client_is_unmanaged(c) || ISFULLSCREEN(c))
		return 0;
	/* A popup or any other child surface sitting on the border grab strip
	 * must keep receiving its own input instead of resizing the parent. */
	if (surface && surface != client_surface(c))
		return 0;
	if (!c->mon || c->mon->isoverview || !VISIBLEON(c, c->mon))
		return 0;

	int32_t t = client_resize_grab(c);
	if (t <= 0)
		return 0;

	const struct wlr_box *g = &c->geom;
	if (x < g->x || x >= g->x + g->width || y < g->y || y >= g->y + g->height)
		return 0;

	t = MANGO_MIN(t, g->width / 2);
	t = MANGO_MIN(t, g->height / 2);

	uint32_t edge = 0;
	if (x < g->x + t)
		edge |= WLR_EDGE_LEFT;
	if (x >= g->x + g->width - t)
		edge |= WLR_EDGE_RIGHT;
	if (y < g->y + t)
		edge |= WLR_EDGE_TOP;
	if (y >= g->y + g->height - t)
		edge |= WLR_EDGE_BOTTOM;

	if (edge && !c->isfloating) {
		if (!ISTILED(c))
			return 0;
		edge = tiled_shared_edges(c, edge);
	}

	/* A snapped window in `traditional` only resizes on its inner edges. */
	if (edge)
		edge = traditional_filter_resize_edges(c, edge);

	return edge;
}

/* Show the cursor the pointer-focused client last set. */
static void pointer_restore_client_cursor(void) {
	if (!last_cursor.valid)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");
	else if (last_cursor.shape)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
							   wlr_cursor_shape_v1_name(last_cursor.shape));
	else if (last_cursor.surface)
		wlr_cursor_set_surface(server.cursor, last_cursor.surface,
							   last_cursor.hotspot_x, last_cursor.hotspot_y);
	else if (last_cursor.valid)
		wlr_cursor_unset_image(server.cursor); /* the client hid it */
}

static const char *resize_cursor_name(uint32_t edge, bool floating) {
	if (floating)
		return wlr_xcursor_get_resize_name((enum wlr_edges)edge);
	return (edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) ? "col-resize"
													 : "row-resize";
}

static void pointer_update_resize_cursor(Client *c,
										 struct wlr_surface *surface) {
	if (server.cursor_mode != CurNormal)
		return;
	if (server.session_locked)
		return;

	uint32_t edge = 0;
	if (config.enable_border_resize && !server.cursor_hidden &&
		!server.seat->drag && c)
		edge = client_resize_edge_at(c, surface, server.cursor->x,
									 server.cursor->y);

	bool floating = edge != 0 && c->isfloating;
	bool changed = edge != server.hover_resize_edge ||
				   floating != server.hover_resize_floating;
	uint32_t previous = server.hover_resize_edge;
	if (changed) {
		server.hover_resize_edge = edge;
		server.hover_resize_floating = floating;
	}

	if (server.cursor_hidden)
		return;

	if (edge) {
		/* The strip owns the cursor while it is hovered. Re-applying is a
		 * no-op when unchanged (wlr_cursor_set_xcursor compares names), so
		 * this also repairs the image after an idle hide. */
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
							   resize_cursor_name(edge, floating));
	} else if (changed && previous && !server.seat->drag) {
		/* Leaving the strip hands the cursor back to the client. When the
		 * pointer stays on the surface that already has pointer focus, put
		 * back the cursor that client last set. Do not clear and re-enter
		 * the pointer focus for this: X11 clients see that as the pointer
		 * leaving their window, and Zoom closes its pop-outs on it. Moving
		 * onto another surface (or none) is handled by pointer_focus(). */
		if (surface && surface == server.seat->pointer_state.focused_surface) {
			if (last_cursor.valid)
				pointer_restore_client_cursor();
			else
				mango_seat_pointer_clear_focus(server.seat);
		}
	}
}

void pointer_resize_floating_window(Client *gc, double x, double y) {
	uint32_t edge = server.resize_edge;
	int32_t bw = (int32_t)gc->bw;
	int32_t min_w = 1 + 2 * bw;
	int32_t min_h = 1 + 2 * bw + client_group_bar_inset(gc);
	int32_t cdx = 0, cdy = 0;
	struct wlr_box box = gc->geom;

	if (edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
		cdx = (int32_t)round(x) - server.grab_offset_x;
		if (edge & WLR_EDGE_RIGHT) {
			if (gc->geom.width + cdx < min_w)
				cdx = min_w - gc->geom.width;
			box.width = gc->geom.width + cdx;
		} else {
			if (gc->geom.width - cdx < min_w)
				cdx = gc->geom.width - min_w;
			box.x = gc->geom.x + cdx;
			box.width = gc->geom.width - cdx;
		}
	}

	if (edge & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
		cdy = (int32_t)round(y) - server.grab_offset_y;
		if (edge & WLR_EDGE_BOTTOM) {
			if (gc->geom.height + cdy < min_h)
				cdy = min_h - gc->geom.height;
			box.height = gc->geom.height + cdy;
		} else {
			if (gc->geom.height - cdy < min_h)
				cdy = gc->geom.height - min_h;
			box.y = gc->geom.y + cdy;
			box.height = gc->geom.height - cdy;
		}
	}

	gc->float_geom = box;

	resize(gc, box, (ResizeOpts){.interact = 1, .drag_edge = edge});
	server.grab_offset_x += cdx;
	server.grab_offset_y += cdy;
}

bool pointer_begin_move_resize(Client *gc, uint32_t mode, double x, double y,
							   uint32_t edge) {
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return false;

	if (!gc || (mode != CurMove && mode != CurResize) ||
		client_is_unmanaged(gc) ||
		(mode == CurResize && (gc->isfullscreen || gc->ismaximizescreen)) ||
		/* Gimbal: a floating fullscreen window stays put; upstream's
		 * fullscreen drag only handles tiled windows. */
		(mode == CurMove && gc->isfullscreen && gc->isfloating)) {
		server.grab_client = NULL;
		return false;
	}

	/* A snapped window's outer edge sits against the screen: a resize grab
	 * there must do nothing rather than stretch it out of its zone. */
	if (mode == CurResize && traditional_outer_edge_noop(gc, edge, x, y)) {
		server.grab_client = NULL;
		return false;
	}

	server.grab_wsov_handin = false;
	/* Gimbal (O4a): remember the window before anything below changes it,
	 * so a release over the bar can put it back. */
	server.grab_restore.valid = mode == CurMove;
	if (mode == CurMove) {
		server.grab_restore.tags = gc->tags;
		server.grab_restore.geom = gc->geom;
		server.grab_restore.float_geom = gc->float_geom;
		server.grab_restore.trad_float_geom = gc->trad_float_geom;
		server.grab_restore.isfloating = gc->isfloating;
		server.grab_restore.ismaximizescreen = gc->ismaximizescreen;
		server.grab_restore.isfullscreen = gc->isfullscreen;
		server.grab_restore.iscustomsize = gc->iscustomsize;
		server.grab_restore.trad_zone = gc->trad_zone;
		server.grab_restore.trad_floated = gc->trad_floated;
	}

	/* Gimbal: a maximized window keeps its maximize state across the drag
	 * (below); upstream's prepare/restore handles a tiled fullscreen one. */
	if (mode == CurMove && (!gc->ismaximizescreen || gc->isfullscreen))
		client_drag_prepare_move(gc);

	server.grab_client = gc;
	server.grab_button = 0;
	server.grab_is_border_resize = edge != 0;
	/* A maximized window keeps its maximize state across the drag. A move
	 * grab un-maximizes once it actually moves, so the window follows the
	 * pointer as a float. */
	server.grab_was_maximized = gc->ismaximizescreen != 0;
	server.grab_was_floating = gc->isfloating != 0;
	server.grab_unmaximize_pending =
		server.grab_was_maximized && mode == CurMove;
	/* A maximized drag writes the maximized box into float_geom on every
	 * motion; keep the real floating geometry so Restore and a later
	 * togglefloating still work after the drag. */
	if (server.grab_was_maximized) {
		server.grab_float_geom = gc->float_geom;
		server.grab_iscustomsize = gc->iscustomsize;
	}
	server.grab_trad_unsnap_zone = 0;
	server.grab_trad_split = TRAD_SPLIT_NONE;
	server.grab_trad_origin = false;
	server.grab_group_whole = false;

	/* Grabbing the inner edge of a snapped window resizes the split line
	 * (border grabs and Super+right-drag alike); outer edges do nothing. */
	if (mode == CurResize &&
		traditional_begin_split_resize(gc, edge, x, y))
		return true;

	/* A grab on a snapped window only unsnaps once it actually moves, so a
	 * plain click leaves the window snapped. */
	if (mode == CurMove && gc->isfloating)
		traditional_drag_begin(gc);

	switch (server.cursor_mode = mode) {
	case CurMove:
		if (server.grab_was_maximized) {
			/* A maximized window keeps its maximize state and its kind:
			 * no floating, no drag card. It moves at its maximized size. */
			server.grab_offset_x = (int32_t)(x - gc->geom.x);
			server.grab_offset_y = (int32_t)(y - gc->geom.y);
		} else {
			/* Remember the tiled geometry: a drop onto a `traditional`
			 * view without a usable saved float size falls back to it. */
			if (!gc->isfloating)
				server.grab_tile_geom = gc->geom;
			client_drag_begin(gc, x, y);
		}
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "grab");
		break;
	case CurResize:
		if (gc->isfloating) {
			uint32_t resize_edge = edge;
			if (resize_edge == 0) {
				int32_t corner = config.drag_corner;
				if (corner == 4)
					corner =
						(x - gc->geom.x < gc->geom.x + gc->geom.width - x ? 0
																		  : 1) +
						(y - gc->geom.y < gc->geom.y + gc->geom.height - y ? 0
																		   : 2);
				resize_edge = (corner & 1) ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT;
				resize_edge |= (corner & 2) ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP;
			}
			server.resize_edge = resize_edge;

			int32_t grab_x = (int32_t)round(x);
			int32_t grab_y = (int32_t)round(y);
			/* A border grab already sits on the grabbed edge; only the
			 * drag_corner path warps the pointer onto it. */
			if (config.drag_warp_cursor && edge == 0) {
				double warp_x = x, warp_y = y;
				if (resize_edge & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) {
					grab_x = (resize_edge & WLR_EDGE_RIGHT)
								 ? gc->geom.x + gc->geom.width
								 : gc->geom.x;
					warp_x = grab_x;
				}
				if (resize_edge & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) {
					grab_y = (resize_edge & WLR_EDGE_BOTTOM)
								 ? gc->geom.y + gc->geom.height
								 : gc->geom.y;
					warp_y = grab_y;
				}
				wlr_cursor_warp_closest(server.cursor, NULL, warp_x, warp_y);
			}
			server.grab_offset_x = grab_x;
			server.grab_offset_y = grab_y;

			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   resize_cursor_name(resize_edge, true));
		} else {
			wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
								   edge ? resize_cursor_name(edge, false)
										: "grab");
		}
		break;
	}

	server.grab_pointer_x = server.cursor->x;
	server.grab_pointer_y = server.cursor->y;

	/* Gimbal (O4a): tell bars a window move started. */
	if (mode == CurMove) {
		server.drag_target_tag = 0;
		server.drag_target_mon = NULL;
		server.drag_over_bar = false;
		printstatus(IPC_WATCH_DRAG);
	}
	return true;
}

static int pointer_drag_status_idle_pending;
static void pointer_drag_status_idle(void *data) {
	(void)data;
	pointer_drag_status_idle_pending = 0;
	printstatus(IPC_WATCH_DRAG);
}

/* Gimbal (O4a): a window move ended (whatever path ended it). Clear the bar
 * target and tell bars once the grab state has settled. */
void pointer_drag_ended(void) {
	server.drag_target_tag = 0;
	server.drag_target_mon = NULL;
	server.drag_over_bar = false;
	server.grab_restore.valid = false;
	if (!pointer_drag_status_idle_pending && server.event_loop) {
		pointer_drag_status_idle_pending = 1;
		wl_event_loop_add_idle(server.event_loop, pointer_drag_status_idle,
							   NULL);
	}
}

/* Gimbal (O4a): a bar (TOP or OVERLAY layer-shell surface) under the
 * pointer, ignoring the drag card above it. */
static bool pointer_bar_layer_at(double x, double y,
								 struct wlr_surface **psurface, double *psx,
								 double *psy, LayerSurface **player) {
	static const int bar_layers[] = {LyrOverlay, LyrTop};
	for (size_t i = 0; i < sizeof(bar_layers) / sizeof(bar_layers[0]); i++) {
		double nx = 0, ny = 0;
		struct wlr_scene_node *node = mango_scene_node_at(
			&server.layers_wrap[bar_layers[i]]->node, x, y, &nx, &ny);
		if (!node || node->type != WLR_SCENE_NODE_BUFFER)
			continue;
		MangoSceneNode *data = mango_scene_node_find(node);
		if (!data || data->type != LayerShell)
			continue;
		struct wlr_scene_surface *scene_surface =
			wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
		if (!scene_surface)
			continue;
		if (psurface)
			*psurface = scene_surface->surface;
		if (psx)
			*psx = nx;
		if (psy)
			*psy = ny;
		if (player)
			*player = data->owner;
		return true;
	}
	return false;
}

/* Gimbal (O4a r1): a bar named a target tag. Window previews that would
 * mean another drop step aside; without a target the bar strip is ordinary
 * screen, so `traditional`'s top zones (under the bar) keep working. */
void pointer_drag_bar_target_step_aside(void) {
	if (!server.drag_target_tag)
		return;
	traditional_hide_previews(NULL);
	pointer_group_drop_cancel();
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
}

/* Gimbal (O4a): while a window is moved, the bar under the pointer gets
 * enter/motion (never buttons: the press belongs to the move), so it can
 * name a drop target. */
static void pointer_drag_bar_hover(uint32_t time) {
	struct wlr_surface *surface = NULL;
	double sx = 0, sy = 0;
	LayerSurface *bar = NULL;
	if (pointer_bar_layer_at(server.cursor->x, server.cursor->y, &surface, &sx,
							 &sy, &bar)) {
		/* Keep the card off the bar so its numbers stay visible: below a
		 * bar in the upper half of the screen, above one in the lower. */
		Client *gc = server.grab_client;
		if (gc && client_drag_card_active(gc) && bar && bar->mon) {
			struct wlr_box card = gc->drag_card_geom;
			struct wlr_box b = bar->geom;
			bool upper =
				b.y + b.height / 2 < bar->mon->m.y + bar->mon->m.height / 2;
			if (upper && card.y < b.y + b.height + 6)
				card.y = b.y + b.height + 6;
			else if (!upper && card.y + card.height > b.y - 6)
				card.y = b.y - 6 - card.height;
			if (card.y != gc->drag_card_geom.y)
				client_drag_card_update(gc, &card);
		}
		pointer_drag_bar_target_step_aside();
		if (server.seat->pointer_state.focused_surface != surface)
			mango_seat_pointer_notify_enter(server.seat, surface, sx, sy);
		mango_seat_pointer_notify_motion(server.seat, time, sx, sy);
		mango_seat_pointer_notify_frame(server.seat);
		server.drag_over_bar = true;
	} else if (server.drag_over_bar) {
		mango_seat_pointer_notify_clear_focus(server.seat);
		mango_seat_pointer_notify_frame(server.seat);
		server.drag_over_bar = false;
	}
}

/*
 * Gimbal (O4a): a window move released over a bar. The window goes back to
 * where it was when the move began (tags, geometry, floating, maximize,
 * fullscreen, `traditional` zone); then, if the bar named a target tag, it
 * is sent there on the bar's monitor and the view stays where it is.
 */
static bool pointer_end_move_on_bar(void) {
	Client *gc = server.grab_client;
	if (!gc || server.cursor_mode != CurMove || !server.grab_restore.valid)
		return false;
	typeof(server.grab_restore) snap = server.grab_restore;
	uint32_t target_tag = server.drag_target_tag;
	Monitor *target_mon = server.drag_target_mon;

	client_drag_card_cancel(gc);
	pointer_group_drop_cancel();
	traditional_hide_previews(NULL);
	server.grab_group_whole = false;
	server.grab_unmaximize_pending = false;
	server.grab_is_border_resize = false;
	server.grab_was_maximized = false;
	server.grab_trad_split = TRAD_SPLIT_NONE;
	server.grab_trad_unsnap_zone = 0;
	server.grab_trad_origin = false;
	server.grab_wsov_handin = false;
	server.cursor_mode = CurNormal;
	server.grab_client = NULL;
	server.grab_button = 0;
	server.start_drag_window = false;
	server.drop_to_group = false;
	server.group_bar_drag_pending = false;
	server.group_bar_drag_client = NULL;
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
	gc->drag_to_tile = false;
	gc->drag_from_bar = false;
	gc->drag_state_saved = false;
	gc->drag_was_fullscreen = false;
	gc->drag_was_maximizescreen = false;
	pointer_drag_ended();

	if (gc->mon && !gc->iskilling) {
		Monitor *old_mon = gc->mon;
		if (gc->tags != snap.tags) {
			gc->tags = snap.tags;
			client_reparent_group(gc);
		}
		if (gc->isfloating != snap.isfloating)
			client_set_floating(gc, snap.isfloating, false);
		gc->float_geom = snap.float_geom;
		gc->trad_float_geom = snap.trad_float_geom;
		gc->trad_zone = snap.trad_zone;
		gc->trad_floated = snap.trad_floated;
		gc->iscustomsize = snap.iscustomsize;
		if (snap.isfloating && !snap.ismaximizescreen && !snap.isfullscreen)
			resize(gc, snap.geom, (ResizeOpts){.interact = 0});
		if (snap.ismaximizescreen && !gc->ismaximizescreen)
			client_set_maximize_screen(gc, 1, false);
		if (snap.isfullscreen && !gc->isfullscreen)
			client_set_fullscreen(gc, 1, false);

		uint32_t bit = target_tag >= 1 && target_tag <= (uint32_t)config.tag_num
						   ? 1u << (target_tag - 1)
						   : 0;
		if (bit && target_mon && target_mon->wlr_output &&
			target_mon->wlr_output->enabled) {
			if (target_mon == old_mon) {
				gc->tags = bit;
				client_reparent_group(gc);
			} else {
				client_set_monitor_adapted(gc, target_mon, bit, false);
				arrange(target_mon, false, false);
			}
			client_focus(client_focus_top(server.selected_monitor), (FocusOpts){.lift = true});
		}
		arrange(old_mon, false, false);
	}
	mango_seat_pointer_clear_focus(server.seat);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	return true;
}

void pointer_end_grab_client(bool follow_pointer) {
	Client *gc = server.grab_client;
	Monitor *target_mon = NULL;
	bool move_grab = server.cursor_mode == CurMove;
	bool moved;
	bool border_resize;
	bool commit_geometry = false;

	if (!gc || server.session_locked || server.cursor_mode == CurNormal ||
		server.cursor_mode == CurPressed)
		return;
	if (move_grab)
		pointer_drag_ended();

	moved = server.cursor->x != server.grab_pointer_x ||
			server.cursor->y != server.grab_pointer_y;
	if (move_grab)
		client_drag_card_finish(gc);
	pointer_group_drop_cancel();
	server.grab_group_whole = false;
	server.grab_unmaximize_pending = false;
	/* Gimbal (O3): closing an overview mid-drag focused that workspace's
	 * top window; the window being dropped gets the focus back below. */
	bool handed_in = server.grab_wsov_handin;
	server.grab_wsov_handin = false;
	/* A plain click on a resize border must not snap the window; every other
	 * grab keeps snapping as before, even when the pointer never moved. */
	border_resize = server.grab_is_border_resize;
	server.grab_is_border_resize = false;
	bool was_maximized = server.grab_was_maximized;
	server.grab_was_maximized = false;
	/* Undo the maximized box the drag wrote into float_geom. */
	if (was_maximized) {
		gc->float_geom = server.grab_float_geom;
		gc->iscustomsize = server.grab_iscustomsize;
	}
	bool trad_split = server.grab_trad_split != TRAD_SPLIT_NONE;
	server.grab_trad_split = TRAD_SPLIT_NONE;
	server.grab_trad_unsnap_zone = 0;
	/* The first motion unsnaps the window and clears `trad_zone`; keep the
	 * grabbed window's `traditional` origin from grab start. */
	bool trad_grab_origin = server.grab_trad_origin;
	server.grab_trad_origin = false;
	traditional_hide_previews(NULL);

	/* A split-line resize leaves the window snapped; nothing to settle. */
	if (trad_split) {
		server.cursor_mode = CurNormal;
		mango_seat_pointer_clear_focus(server.seat);
		pointer_process_motion(0, NULL, 0, 0, 0, 0);
		server.grab_client = NULL;
		server.start_drag_window = false;
		return;
	}

	/* A plain click on a maximized window must not change anything. */
	if (was_maximized && !moved) {
		server.cursor_mode = CurNormal;
		mango_seat_pointer_clear_focus(server.seat);
		pointer_process_motion(0, NULL, 0, 0, 0, 0);
		server.grab_client = NULL;
		server.start_drag_window = false;
		return;
	}

	server.cursor_mode = CurNormal;
	/* Clear the pointer focus, this way if the cursor is over a surface
	 * we will send an enter event after which the client will provide
	 * us a cursor surface */
	mango_seat_pointer_clear_focus(server.seat);
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
	/* Drop the window off on its new monitor */
	if (gc == server.selected_monitor->sel) {
		server.selected_monitor->sel = NULL;
	}
	target_mon = follow_pointer
					 ? monitor_at_point(server.cursor->x, server.cursor->y)
					 : monitor_at_point(gc->geom.x + gc->geom.width / 2,
										gc->geom.y + gc->geom.height / 2);
	if (!target_mon)
		target_mon = gc->mon;
	set_selected_monitor(target_mon);
	client_update_oldmonname_record(gc, server.selected_monitor);
	client_set_monitor(gc, server.selected_monitor, 0, true);
	/* if the view changed mid-drag, drop onto the current tag
	 * instead of silently returning to the original one */
	if (!VISIBLEON(gc, server.selected_monitor))
		gc->tags =
			server.selected_monitor->tagset[server.selected_monitor->seltags];
	server.selected_monitor->prevsel = ISTILED(server.selected_monitor->sel)
										   ? server.selected_monitor->sel
										   : NULL;
	server.selected_monitor->sel = gc;
	server.grab_client = NULL;
	server.grab_button = 0;
	server.start_drag_window = false;
	Monitor *tm = server.selected_monitor;
	bool tm_trad = tm && traditional_is_active(tm);
	/* A snapped window, or one floated only by `traditional`, from grab
	 * start (the first motion already unsnapped it). */
	bool trad_origin = !gc->drag_to_tile && trad_grab_origin;

	if (move_grab) {
		/* Gimbal: a tiled window dropped on a `traditional` view becomes a
		 * float there, so its pre-drag fullscreen state is dropped. */
		if (gc->drag_to_tile && config.drag_tile_to_tile && tm_trad) {
			gc->drag_state_saved = false;
			gc->drag_was_fullscreen = false;
			gc->drag_was_maximizescreen = false;
		} else {
			client_drag_restore_state(gc);
		}
	}
	if (gc->drag_to_tile && config.drag_tile_to_tile) {
		if (tm_trad) {
			/* A tiled window dropped onto a `traditional` view becomes a
			 * floating window of that view and goes through the zone rules.
			 * Use a sensible size (the saved float size when it has one,
			 * else the tiled size, clamped to 90%), centred under the
			 * pointer so a drop outside the zones floats where it was
			 * dropped. */
			gc->drag_to_tile = false;
			gc->trad_floated = true;
			struct wlr_box box = gc->drag_tile_float_backup_geom;
			if (box.width <= 0 || box.height <= 0) {
				box = server.grab_tile_geom;
				if (box.width <= 0 || box.height <= 0)
					box = gc->geom;
			}
			int32_t maxw = tm->m.width * 9 / 10;
			int32_t maxh = tm->m.height * 9 / 10;
			if (box.width > maxw)
				box.width = maxw;
			if (box.height > maxh)
				box.height = maxh;
			if (box.width <= 0 || box.height <= 0) {
				box.width = tm->m.width / 2;
				box.height = tm->m.height / 2;
			}
			box.x = (int32_t)round(server.cursor->x) - box.width / 2;
			box.y = (int32_t)round(server.cursor->y) - box.height / 2;
			traditional_clamp_to_monitor(tm, &box);
			gc->trad_float_geom = box;
			gc->float_geom = box;
			gc->trad_zone = TRAD_NONE;
			gc->iscustomsize = 1;
			resize(gc, box, (ResizeOpts){.interact = 0});
			traditional_handle_drop(gc);
		} else {
			client_drag_place_tile(gc);
			gc->float_geom = gc->drag_tile_float_backup_geom;
		}
	} else if (trad_origin && tm && !tm_trad) {
		/* A `traditional` window dropped on a tiling view tiles there, even
		 * on an empty monitor. Its last floating size stays in float_geom. */
		gc->trad_zone = TRAD_NONE;
		gc->trad_floated = false;
		client_drag_place_tile(gc);
	} else if (was_maximized) {
		int32_t zone = tm ? traditional_zone_at(tm, server.cursor->x,
												server.cursor->y)
						  : TRAD_NONE;
		if (tm && zone != TRAD_NONE && zone != TRAD_MAX &&
			traditional_is_active(tm)) {
			/* `traditional`: a maximized window dropped on an edge or a
			 * corner un-maximizes and snaps there, like Windows. The old
			 * zone underneath is replaced by the new one. */
			gc->trad_zone = TRAD_NONE;
			client_set_maximize_screen(gc, 0, true);
			traditional_handle_drop(gc);
		} else {
			/* Re-maximize on the monitor and tag the drag ended on. The
			 * window never lost its maximize state, so un-maximize, the
			 * window menu's Restore and foreign-toplevel all keep working. */
			client_set_maximize_screen(gc, 1, true);
		}
	} else if (!border_resize || moved) {
		if (server.selected_monitor &&
			traditional_is_active(server.selected_monitor))
			traditional_handle_drop(gc);
		else
			apply_window_snap(gc);
		/* A drop into a zone and a maximize have sent the new size already. */
		commit_geometry = gc->isfloating && gc->mon && !gc->mon->isoverview &&
						  !workspace_overview_is_active_on(gc->mon) &&
						  gc->trad_zone == TRAD_NONE && !gc->ismaximizescreen &&
						  (move_grab || config.enable_floating_snap);
	}
	gc->drag_to_tile = false;
	gc->drag_from_bar = false;
	if (commit_geometry)
		resize(gc, gc->geom, (ResizeOpts){.interact = 0});
	if (handed_in && !gc->iskilling && gc->mon && VISIBLEON(gc, gc->mon))
		client_focus(gc, (FocusOpts){.lift = true});
	if (gc->group_bar_shown) {
		client_group_bar_schedule_hide(gc);
	}
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
}

static void group_drop_unmaximize(Client *c);

/*
 * Gimbal (O3): the workspace overview was opened while a window is being
 * moved. Make sure the drag is on a card (a maximized grab un-maximizes now,
 * as its first motion would), keep the card above the overview, keep the
 * grab cursor and show the drop target at once.
 */
void pointer_wsov_handin(void) {
	Client *gc = server.grab_client;
	if (!gc || server.cursor_mode != CurMove)
		return;
	server.grab_wsov_handin = true;
	if (server.grab_unmaximize_pending)
		group_drop_unmaximize(gc);
	if (traditional_drag_unsnap_pending())
		traditional_drag_unsnap(gc, server.cursor->x, server.cursor->y);
	if (!client_drag_card_active(gc)) {
		struct wlr_box card = gc->geom;
		card.x = (int32_t)round(server.cursor->x) - server.grab_offset_x;
		card.y = (int32_t)round(server.cursor->y) - server.grab_offset_y;
		client_drag_card_begin(gc, &card);
	}
	pointer_group_drop_cancel();
	traditional_hide_previews(NULL);
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
	if (!server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "grab");
	client_drag_move(gc, server.cursor->x, server.cursor->y, true);
}

/* The window under the dragged one, ignoring the drag itself. Whether the
 * pointer is over its body, its border or its bar does not matter. */
static Client *client_at_point_ignoring(double x, double y, Client *ignore) {
	bool scene_hit = false, bar_hit = false;
	Client *c = NULL;
	MangoBarDecoration *bar = NULL;

	/* Borrow the transparency flag so the dragged window cannot swallow the
	 * hit test aimed at the window underneath it. */
	if (ignore) {
		scene_hit = mango_scene_node_get_ignore_hit(&ignore->scene->node);
		mango_scene_node_set_ignore_hit(&ignore->scene->node, true);
		if (ignore->group_bar) {
			bar_hit = mango_scene_node_get_ignore_hit(
				&ignore->group_bar->scene->node);
			mango_scene_node_set_ignore_hit(&ignore->group_bar->scene->node,
											true);
		}
	}

	node_at_point(x, y, NULL, &c, NULL, &bar, NULL, NULL);

	if (ignore) {
		mango_scene_node_set_ignore_hit(&ignore->scene->node, scene_hit);
		if (ignore->group_bar)
			mango_scene_node_set_ignore_hit(&ignore->group_bar->scene->node,
											bar_hit);
	}

	Client *owner = c ? c
					  : (bar && bar->node_data ? (Client *)bar->node_data
											   : NULL);
	if (!owner)
		return NULL;
	if (ignore && client_group_head(owner) == client_group_head(ignore))
		return NULL;

	Client *active = client_group_active(owner);
	if (!active || active == ignore || client_is_unmanaged(active) ||
		active->iskilling || !active->mon || active->mon->isoverview)
		return NULL;
	return active;
}

/* A `traditional` snap strip or corner owns the pointer: the dwell does not
 * count and the drop snaps instead of grouping. */
static bool group_drop_in_snap_zone(void) {
	Monitor *m = monitor_at_point(server.cursor->x, server.cursor->y);
	return m && traditional_is_active(m) &&
		   traditional_zone_at(m, server.cursor->x, server.cursor->y) !=
			   TRAD_NONE;
}

void pointer_group_drop_cancel(void) {
	if (server.group_drop_armed && server.group_drop_candidate)
		client_group_drop_indicator(server.group_drop_candidate, false);
	server.group_drop_armed = false;
	server.group_drop_candidate = NULL;
	server.group_drop_at = 0;
	if (server.group_drop_timer)
		wl_event_source_timer_update(server.group_drop_timer, 0);
}

static void group_drop_hide_previews(void) {
	if (server.drop_client) {
		server.drop_client->enable_drop_area_draw = false;
		client_set_drop_area(server.drop_client);
		server.drop_client = NULL;
	}
	traditional_hide_previews(NULL);
}

static int group_drop_timer_cb(void *data) {
	server.group_drop_at = 0;
	if (!config.group_drop_hover_ms || server.cursor_mode != CurMove ||
		server.grab_group_whole || !server.grab_client ||
		!server.group_drop_candidate) {
		pointer_group_drop_cancel();
		return 0;
	}

	Client *cand = server.group_drop_candidate;
	Client *now =
		client_at_point_ignoring(server.cursor->x, server.cursor->y,
								 server.grab_client);
	if (now != cand || group_drop_in_snap_zone()) {
		pointer_group_drop_cancel();
		return 0;
	}

	/* Armed: the whole candidate is the drop target. The normal tile and
	 * zone previews give way to the indicator. */
	server.group_drop_armed = true;
	client_group_drop_indicator(cand, true);
	group_drop_hide_previews();
	return 0;
}

static void group_drop_update(Client *drag) {
	if (!drag || server.cursor_mode != CurMove || drag->isfullscreen ||
		!config.group_drop_hover_ms) {
		pointer_group_drop_cancel();
		return;
	}
	if (group_drop_in_snap_zone()) {
		pointer_group_drop_cancel();
		return;
	}

	Client *cand = client_at_point_ignoring(server.cursor->x,
											server.cursor->y, drag);
	if (cand == server.group_drop_candidate)
		return;

	pointer_group_drop_cancel();
	if (!cand)
		return;

	server.group_drop_candidate = cand;
	uint32_t delay = (uint32_t)config.group_drop_hover_ms;
	server.group_drop_at = get_now_in_ms() + delay;
	if (!server.group_drop_timer) {
		server.group_drop_timer = wl_event_loop_add_timer(
			server.event_loop, group_drop_timer_cb, NULL);
	}
	if (server.group_drop_timer)
		wl_event_source_timer_update(server.group_drop_timer, (int32_t)delay);
}

/* A maximized window that starts moving restores to its pre-maximize size
 * under the pointer, then follows it like any other floating drag. */
static void group_drop_unmaximize(Client *c) {
	if (!c || !server.grab_unmaximize_pending)
		return;
	server.grab_unmaximize_pending = false;

	bool was_floating = server.grab_was_floating;
	struct wlr_box restore = server.grab_float_geom;
	if (restore.width <= 0 || restore.height <= 0)
		restore = c->float_geom;
	if (restore.width <= 0 || restore.height <= 0)
		restore = c->geom;
	int32_t old_x = server.grab_offset_x;

	int32_t bar_h = client_group_bar_inset(c);
	if (bar_h <= 0)
		bar_h = (int32_t)config.group_bar_height;
	if (bar_h <= 0)
		bar_h = 1;

	/* client_set_maximize_screen refuses to touch the grab client, and an
	 * internal focus pass during it must not run the CurMove block. Suspend
	 * the grab for the call and restore it afterwards. */
	Client *saved_grab = server.grab_client;
	int32_t saved_mode = (int32_t)server.cursor_mode;
	server.grab_client = NULL;
	server.cursor_mode = CurNormal;
	client_set_maximize_screen(c, 0, false);
	server.grab_client = saved_grab;
	server.cursor_mode = (uint32_t)saved_mode;

	if (restore.width > 0 && restore.height > 0) {
		c->float_geom = restore;
		c->geom = restore;
	}
	if (!was_floating) {
		/* A tiled window goes back to tiling on drop, as a tiled drag. */
		server.grab_tile_geom = c->geom;
		client_drag_begin_floating(c);
	} else {
		client_set_floating(c, 1, false);
		resize(c, c->float_geom, (ResizeOpts){.interact = 1});
	}
	c->iscustomsize = 1;

	int32_t rel_x = old_x < 0 ? 0 : old_x;
	if (rel_x > c->geom.width - 1)
		rel_x = c->geom.width - 1;
	int32_t rel_y = server.grab_offset_y < 0 ? 0 : server.grab_offset_y;
	if (rel_y > bar_h - 1)
		rel_y = bar_h - 1;
	server.grab_offset_x = rel_x;
	server.grab_offset_y = rel_y;

	/* From here on it drags like any other window: on upstream's drag card,
	 * at its restored size, with the pointer on its bar. */
	struct wlr_box card = {
		.x = (int32_t)round(server.cursor->x) - rel_x,
		.y = (int32_t)round(server.cursor->y) - rel_y,
		.width = c->geom.width,
		.height = c->geom.height,
	};
	client_drag_card_begin(c, &card);

	server.grab_was_maximized = false;
	server.grab_iscustomsize = 1;
	c->need_output_flush = true;
}

/* The press that is held began on the window's border, where the app was told
 * a place measured from the border. */
static bool press_on_border;

/* On its border a window's surface has the pointer too, but node_at_point()
 * measures from the border there, not from the surface. */
static bool pointer_on_border(Client *c) {
	struct wlr_scene_node *node = mango_scene_node_at(
		&c->scene->node, server.cursor->x, server.cursor->y, NULL, NULL);
	return node && node->type == WLR_SCENE_NODE_RECT;
}

/* Where the pointer is on `surface`, of the mapped window `c` or of layer `l`,
 * also when it has left it. False when the scene cannot tell. */
static bool pointer_layout_to_surface(struct wlr_surface *surface, Client *c,
									  LayerSurface *l, double *sx, double *sy) {
	struct wlr_surface *root = wlr_surface_get_root_surface(surface);
	struct wlr_scene_tree *tree;
	double x = server.cursor->x, y = server.cursor->y;

	/* Popups have a tree of their own next to the surface's. */
	if (l) {
		tree = root == l->layer_surface->surface ? l->scene : l->popups;
	} else {
		tree = root == client_surface(c) ? c->scene_surface : c->scene;
		/* A window that leaves with its workspace is moved off the screen:
		 * measure as if it still were in its place. */
		if (c->animation.tagouting || !c->scene->node.enabled) {
			x += c->scene->node.x - c->geom.x;
			y += c->scene->node.y - c->geom.y;
		}
	}
	return mango_scene_layout_to_surface(tree, surface, x, y, sx, sy);
}

/*
 * While a button is held, the surface it was pressed on keeps the pointer.
 * Off that surface, over the window's border, its title bar or anything else,
 * go on measuring from where the surface really is, so that a drag has no jump
 * at the edge. That is not c->geom, the frame: the border and the title bar
 * lie between the two, and an app's own shadow margin reaches outside it. The
 * frame of an X11 override-redirect window is not even updated after it maps:
 * Zoom drags its share toolbar by itself, and stale places sent it flying.
 */
void pointer_follow_press(Client **c, struct wlr_surface **surface, double *sx,
						  double *sy) {
	struct wlr_surface *pressed = server.seat->pointer_state.focused_surface;
	Client *w = NULL;
	LayerSurface *l = NULL;

	if (server.cursor_mode != CurPressed || server.seat->drag ||
		toplevel_from_wlr_surface(pressed, &w, &l) < 0)
		return;

	/* A press on the border goes on as it began until the pointer is inside
	 * the window: a small slip must not turn a click there into a drag. */
	bool on_border = w && *c == w && pointer_on_border(w);
	if (*c == w && !on_border)
		press_on_border = false;

	/* On the surface itself the hit test has the answer. */
	if (*surface == pressed && (!on_border || press_on_border))
		return;

	/* The unmap handler destroys a window's scene tree and then calls back
	 * into pointer motion, and the button can stay down long after that: do
	 * not hand on a window whose scene is stale. Ask the window's own surface:
	 * its subsurfaces and popups still count as mapped at that moment. */
	bool gone = w && !client_surface(w)->mapped;

	*c = gone ? NULL : w;
	*surface = pressed;
	if (gone || press_on_border ||
		!pointer_layout_to_surface(pressed, w, l, sx, sy)) {
		*sx = server.cursor->x - (l ? l->scene->node.x : w->geom.x);
		*sy = server.cursor->y - (l ? l->scene->node.y : w->geom.y);
	}
}

void pointer_process_motion(uint32_t time, struct wlr_input_device *device,
							double dx, double dy, double dx_unaccel,
							double dy_unaccel) {
	Monitor *pointer_mon = monitor_at_point(server.cursor->x, server.cursor->y);
	bool move_grab_active = server.cursor_mode == CurMove && server.grab_client;
	bool wsov_active =
		!move_grab_active && (workspace_overview_pointer_is_pressed() ||
							  workspace_overview_is_active_on(pointer_mon));
	if (wsov_active) {
		if (time) {
			mango_relative_pointer_send_relative_motion(
				server.relative_pointer_manager, server.seat,
				(uint64_t)time * 1000, dx, dy, dx_unaccel, dy_unaccel);
			wlr_cursor_move(server.cursor, device, dx, dy);
			pointer_cursor_activity();
			wlr_idle_notifier_v1_notify_activity(server.idle_notifier,
												 server.seat);
			set_selected_monitor(
				monitor_at_point(server.cursor->x, server.cursor->y));
			struct wlr_surface *surface = NULL;
			double sx = 0, sy = 0;
			if (pointer_wsov_direct_layer_at(server.cursor->x, server.cursor->y,
											 &surface, &sx, &sy)) {
				pointer_focus(NULL, surface, sx, sy, time);
				if (workspace_overview_pointer_is_pressed()) {
					workspace_overview_handle_motion(server.cursor->x,
													 server.cursor->y);
				}
			} else {
				pointer_focus(NULL, NULL, 0, 0, time);
				workspace_overview_handle_motion(server.cursor->x,
												 server.cursor->y);
			}
		}
		return;
	}

	double sx = 0, sy = 0, sx_confined, sy_confined;
	Client *c = NULL;
	MangoBarDecoration *bar = NULL;
	struct wlr_surface *surface = NULL;
	bool should_lock = false;

	/* time is 0 in internal calls meant to restore pointer focus. */
	if (time) {
		pointer_sync_active_constraint_at(server.cursor->x, server.cursor->y);
		mango_relative_pointer_send_relative_motion(
			server.relative_pointer_manager, server.seat, (uint64_t)time * 1000,
			dx, dy, dx_unaccel, dy_unaccel);

		if (server.cursor_mode != CurResize && server.cursor_mode != CurMove) {
			struct wlr_pointer_constraint_v1 *constraint = NULL;
			Client *cc = pointer_confine_client(&constraint);
			struct wlr_pointer_constraint_v1 *active = server.active_constraint;

			if (active && active->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
				pointer_constraint_surface_visible(active) &&
				(constraint ||
				 active->surface ==
					 server.seat->pointer_state.focused_surface)) {
				if (pointer_locked_constraint_applies(cc, active)) {
					pointer_follow_constraint_hint(active, cc);
					pointer_locked_applied = true;
					return;
				}

				if (pointer_locked_applied) {
					pointer_locked_applied = false;
					pointer_warp_to_constraint_hint();
				}
			}

			if (cc) {
				double scale = pointer_surface_scale(cc);
				pixman_region32_t *region = &constraint->region;
				struct wlr_box box = pointer_client_warp_box(cc);
				sx = (server.cursor->x - box.x - cc->bw) * scale;
				sy = (server.cursor->y - box.y - cc->bw) * scale;
				if (wlr_region_confine(region, sx, sy, sx + dx * scale,
									   sy + dy * scale, &sx_confined,
									   &sy_confined)) {
					dx = (sx_confined - sx) / scale;
					dy = (sy_confined - sy) / scale;
				} else {
					dx = 0;
					dy = 0;
				}
			}
		}

		Client *rule_client = pointer_confine_rule_client();
		if (!server.active_constraint && rule_client) {
			struct wlr_box box = pointer_client_warp_box(rule_client);
			double min_x = box.x + rule_client->bw + CONFINE_POINTER_MARGIN;
			double min_y = box.y + rule_client->bw + CONFINE_POINTER_MARGIN;
			double max_x = box.x + box.width - rule_client->bw -
						   CONFINE_POINTER_MARGIN - 1;
			double max_y = box.y + box.height - rule_client->bw -
						   CONFINE_POINTER_MARGIN - 1;

			if (max_x < min_x) {
				max_x = min_x;
			}
			if (max_y < min_y) {
				max_y = min_y;
			}
			dx = MANGO_MIN(MANGO_MAX(server.cursor->x + dx, min_x), max_x) -
				 server.cursor->x;
			dy = MANGO_MIN(MANGO_MAX(server.cursor->y + dy, min_y), max_y) -
				 server.cursor->y;
		}

		wlr_cursor_move(server.cursor, device, dx, dy);
		pointer_cursor_activity();
		wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

		Monitor *oldmon = server.selected_monitor;
		set_selected_monitor(
			monitor_at_point(server.cursor->x, server.cursor->y));
		if (oldmon != server.selected_monitor)
			printstatus(IPC_WATCH_MONITOR | IPC_WATCH_ALL_MONITORS);
	}

	/* Find the client under the pointer and send the event along. */
	window_menu_motion(server.cursor->x, server.cursor->y);

	node_at_point(server.cursor->x, server.cursor->y, &surface, &c, NULL, &bar,
				  &sx, &sy);
	Monitor *drop_monitor =
		monitor_at_point(server.cursor->x, server.cursor->y);
	bool wsov_drop_target =
		move_grab_active && workspace_overview_is_active_on(drop_monitor);
	if (wsov_drop_target)
		pointer_focus(NULL, NULL, 0, 0, time);

	client_group_bar_pointer_motion(c, bar);

	/* While a grab owns the pointer the bar under it is not really hovered. */
	if (server.cursor_mode != CurMove && server.cursor_mode != CurResize) {
		MangoBarDecoration *hover = NULL;
		int32_t hover_button = -1;
		if (bar) {
			double lx = server.cursor->x - bar->scene->node.x;
			double ly = server.cursor->y - bar->scene->node.y;
			hover_button = mango_bar_decoration_button_at(bar, lx, ly);
			if (hover_button >= 0 ||
				(!bar->titlebar &&
				 mango_bar_decoration_close_contains(bar, lx, ly))) {
				hover = bar;
				if (hover_button < 0)
					hover_button = 2;
			}
		}
		if (server.group_bar_hover != hover ||
			server.group_bar_hover_button != hover_button) {
			if (server.group_bar_hover)
				mango_bar_decoration_set_hover_button(server.group_bar_hover,
													  -1);
			if (hover)
				mango_bar_decoration_set_hover_button(hover, hover_button);
			server.group_bar_hover = hover;
			server.group_bar_hover_button = hover_button;
		}
	}

	pointer_follow_press(&c, &surface, &sx, &sy);

	/* Update drag icon's position */
	wlr_scene_node_set_position(&server.drag_icon->node,
								(int32_t)round(server.cursor->x),
								(int32_t)round(server.cursor->y));

	if (server.group_bar_drag_pending) {
		double ddx = server.cursor->x - server.group_bar_drag_x;
		double ddy = server.cursor->y - server.group_bar_drag_y;
		if (ddx * ddx + ddy * ddy >= 25.0) {
			Client *dc = server.group_bar_drag_client;
			bool whole_group = server.group_bar_drag_whole_group;
			server.group_bar_drag_pending = false;
			server.group_bar_drag_client = NULL;
			server.group_bar_drag_whole_group = false;
			/* A drag cancels the menu this right-press would have opened. */
			server.group_bar_menu_pending = false;
			server.group_bar_menu_client = NULL;
			if (dc && !dc->iskilling) {
				/* Left-drag on a tab tears it out of its group; a
				 * right-drag moves the whole group and leaves it
				 * together. */
				if (!whole_group && client_is_group_member(dc))
					client_group_leave(dc);
				client_focus(dc, (FocusOpts){.lift = true});
				dc->drag_from_bar = true;
				if (pointer_begin_move_resize(dc, CurMove, server.cursor->x,
											  server.cursor->y, 0)) {
					/* The release that ends this grab is the button that
					 * started it: right for a whole-group drag. */
					server.grab_button = whole_group ? BTN_RIGHT : BTN_LEFT;
					server.grab_group_whole =
						whole_group && client_is_group_member(dc);
					if (server.grab_group_whole)
						pointer_group_drop_cancel();
				}
				client_group_bar_hold(dc);
			}
		}
	}

	pointer_update_resize_cursor(c, surface);

	/* If we are currently grabbing the mouse, handle and return */
	if (server.cursor_mode == CurMove) {
		if (!server.grab_client) {
			/* An internal focus pass can run while a grab is being
			 * rewritten (a maximized window un-maximizing). */
			server.cursor_mode = CurNormal;
			return;
		}
		/* A grab that started on a snapped window unsnaps with the first
		 * motion: the saved floating size goes under the pointer. */
		if (traditional_drag_unsnap_pending())
			traditional_drag_unsnap(server.grab_client, server.cursor->x,
									server.cursor->y);

		/* A maximized window restores once it actually moves: at once for a
		 * bar drag (that grab only starts after 5 px), after 5 px for a
		 * Super+drag that began on the press. */
		if (server.grab_unmaximize_pending) {
			bool past = server.grab_client->drag_from_bar;
			if (!past) {
				double ddx = server.cursor->x - server.grab_pointer_x;
				double ddy = server.cursor->y - server.grab_pointer_y;
				past = ddx * ddx + ddy * ddy >= 25.0;
			}
			if (past)
				group_drop_unmaximize(server.grab_client);
		}

		/* Hover-to-group replaces upstream's drop-on-bar join. */
		Client *closet_drop_client = NULL;
		server.drop_to_group = false;
		/* A right-drag that carries a whole group never joins it into a
		 * window it dwells over. */
		if (wsov_drop_target || server.grab_group_whole)
			pointer_group_drop_cancel();
		else
			group_drop_update(server.grab_client);

		Monitor *pm = monitor_at_point(server.cursor->x, server.cursor->y);
		bool over_trad = pm && traditional_is_active(pm);
		/* A snapped window, or one floated only by `traditional`, is on
		 * its way to a tiling view: show the tile drop target there. */
		bool trad_to_tile = !server.grab_client->drag_to_tile &&
							server.grab_trad_origin;
		if (server.group_drop_armed) {
			/* Grouping owns the drop: no tile preview, no zone preview. */
			group_drop_hide_previews();
		} else {
			/* Over a `traditional` view the zone preview replaces the tile
			 * drop target; moving back over a tiling view restores it. */
			if (wsov_drop_target)
				closet_drop_client = NULL;
			else if (!over_trad &&
				((config.drag_tile_to_tile &&
				  server.grab_client->drag_to_tile) ||
				 trad_to_tile))
				closet_drop_client =
					client_drag_find_closest_tiled(server.grab_client);
			else
				closet_drop_client = NULL;

			if (closet_drop_client && server.drop_client &&
				closet_drop_client != server.drop_client) {
				server.drop_client->enable_drop_area_draw = false;
				client_set_drop_area(server.drop_client);
				server.drop_client = closet_drop_client;
				server.drop_client->enable_drop_area_draw = true;
				client_set_drop_area(server.drop_client);
			} else if (closet_drop_client) {
				server.drop_client = closet_drop_client;
				server.drop_client->enable_drop_area_draw = true;
				client_set_drop_area(server.drop_client);
			} else if (!wsov_drop_target && server.drop_client) {
				server.drop_client->enable_drop_area_draw = false;
				client_set_drop_area(server.drop_client);
				server.drop_client = NULL;
			}
			/* Live zone preview of the `traditional` layout, owned by the
			 * monitor under the pointer. Shown for a dragged float and for
			 * a maximized grab (edge, corner and top zones); every other
			 * monitor's preview is hidden so none is stranded there. */
			bool preview_ok =
				(server.grab_client->isfloating &&
				 !server.grab_client->drag_to_tile) ||
				server.grab_client->drag_to_tile ||
				server.grab_was_maximized;
			traditional_hide_previews(pm);
			/* Gimbal (O3): no zone preview under a workspace overview. */
			if (preview_ok && pm && traditional_is_active(pm) &&
				!wsov_drop_target)
				traditional_show_preview(
					pm, traditional_zone_at(pm, server.cursor->x,
											server.cursor->y));
			else if (pm)
				traditional_hide_preview(pm);
		}
		/* Move the card (or the window itself) under the pointer. */
		client_drag_move(server.grab_client, server.cursor->x,
						 server.cursor->y, wsov_drop_target);
		if (!wsov_drop_target)
			pointer_drag_bar_hover(time);
		return;
	} else if (server.cursor_mode == CurResize) {
		if (server.grab_trad_split != TRAD_SPLIT_NONE) {
			traditional_split_resize(server.grab_client);
			return;
		}
		if (server.grab_client->isfloating) {
			server.grab_client->iscustomsize = 1;
			Monitor *m = server.grab_client->mon;
			if (m && m->last_resize_frame != m->frame_serial) {
				m->last_resize_frame = m->frame_serial;
				pointer_resize_floating_window(
					server.grab_client, server.cursor->x, server.cursor->y);
			}
			return;
		} else {
			resize_tile_client(server.grab_client, true, 0, 0);
			return;
		}
	}

	/* If there's no client surface under the cursor, set the cursor image
	 * to a default. This is what makes the cursor image appear when you
	 * move it off of a client or over its border. */
	if (!surface && !server.seat->drag && !server.cursor_hidden)
		wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");

	if (c && c->mon && !c->animation.running &&
		(INSIDEMON(c) || !ISSCROLLTILED(c))) {
		server.scroller_focus_lock = 0;
	}

	should_lock = false;
	double speed = 0.0f;

	if (config.edge_scroller_pointer_focus) {
		speed = sqrt(dx * dx + dy * dy);
	}

	if (!server.scroller_focus_lock || !(c && c->mon && !INSIDEMON(c))) {
		if (c && c->mon && ISSCROLLTILED(c) && is_scroller_layout(c->mon) &&
			!INSIDEMON(c)) {
			should_lock = true;
		}

		if (!((!config.edge_scroller_pointer_focus ||
			   speed < config.edge_scroller_focus_allow_speed) &&
			  c && c->mon && ISSCROLLTILED(c) && is_scroller_layout(c->mon) &&
			  !INSIDEMON(c))) {
			pointer_focus(c, surface, sx, sy, time);
		}

		if (should_lock && c && c->mon && ISTILED(c) && c == c->mon->sel) {
			server.scroller_focus_lock = 1;
		}
	}

	/* Internal focus rebases need an explicit frame for clients to process. */
	if (!time) {
		mango_seat_pointer_notify_frame(server.seat);
	}
}

void handle_cursor_motion(struct wl_listener *listener, void *data) {
	/* This event is forwarded by the cursor when a pointer emits a
	 * _relative_ pointer motion event (i.e. a delta) */
	struct wlr_pointer_motion_event *event = data;
	ipc_notify_device_event(&event->pointer->base);
	/* The cursor doesn't move unless we tell it to. The cursor
	 * automatically handles constraining the motion to the output layout,
	 * as well as any special configuration applied for the specific input
	 * device which generated the event. You can pass NULL for the device if
	 * you want to move the cursor around without any input. */

	if (check_trackpad_disabled(event->pointer)) {
		return;
	}

	pointer_process_motion(event->time_msec, &event->pointer->base,
						   event->delta_x, event->delta_y, event->unaccel_dx,
						   event->unaccel_dy);
	/* Gimbal (O4a): a tag preview goes once the pointer leaves its bar. */
	tag_preview_pointer_motion();
	toggle_hotarea(server.cursor->x, server.cursor->y);
	cursor_shake_motion(event->time_msec, event->delta_x, event->delta_y);
}
void pointer_focus(Client *c, struct wlr_surface *surface, double sx, double sy,
				   uint32_t time) {
	struct timespec now;

	/* A data-device drag owns pointer focus, while its keyboard grab keeps the
	 * previous keyboard surface. Do not turn each drag motion into a focus
	 * change: the keyboard focus would be restored after the drag ends. */
	/* A window just brought up (new, activated, keyboard switch) keeps focus
	 * while the pointer stays over the window it was already on. */
	bool held = config.sloppyfocus && time && !server.start_drag_window &&
				!server.seat->drag && focus_hold_blocks(c);

	if (config.sloppyfocus && !held && !server.start_drag_window &&
		!server.seat->drag && c && time && c->scene &&
		c->scene->node.enabled &&
		(!c->mon || !is_overcircle_mode(c->mon)) && !c->animation.tagining &&
		(surface != server.seat->pointer_state.focused_surface ||
		 (server.selected_monitor && server.selected_monitor->sel &&
		  server.selected_monitor->sel != c)) &&
		!client_is_unmanaged(c) && VISIBLEON(c, c->mon))
		client_focus(c, (FocusOpts){.sloppy = true});

	if (server.active_constraint && !pointer_constraint_activation_allowed(
										server.active_constraint, surface))
		pointer_deactivate_active_constraint();

	/* If surface is NULL, clear pointer focus */
	if (!surface) {
		mango_seat_pointer_notify_clear_focus(server.seat);
		return;
	}

	if (!time) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		time = now.tv_sec * 1000 + now.tv_nsec / 1000000;
	}

	/* Let the client know that the mouse cursor has entered one
	 * of its surfaces, and make keyboard focus follow if desired.
	 * wlroots makes this a no-op if surface is already focused */

	/* X11 windows use physical sizes, so surface-local coordinates are also
	 * multiplied by xwayland_scale. */
	double scale = pointer_surface_scale(c);
	sx *= scale;
	sy *= scale;

	if (!c || !c->mon || !c->mon->isoverview) {
		// don't let window get pointer focus,
		// avoid game window force grab pointer in overview mode
		struct wlr_surface *old_focus =
			server.seat->pointer_state.focused_surface;
		mango_seat_pointer_notify_enter(server.seat, surface, sx, sy);

		if (surface != old_focus) {
			/* A new surface sets its own cursor after the enter. */
			last_cursor.valid = false;
			struct wlr_pointer_constraint_v1 *constraint;
			wl_list_for_each(constraint,
							 &server.pointer_constraints->constraints, link) {
				if (constraint->surface == surface) {
					pointer_constrain_cursor(constraint);
					break;
				}
			}
		}
	}

	mango_seat_pointer_notify_motion(server.seat, time, sx, sy);
}

void handle_request_start_drag(struct wl_listener *listener, void *data) {
	struct wlr_seat_request_start_drag_event *event = data;

	if (wlr_seat_validate_pointer_grab_serial(server.seat, event->origin,
											  event->serial))
		wlr_seat_start_pointer_drag(server.seat, event->drag, event->serial);
	else
		wlr_data_source_destroy(event->drag->source);
}

void handle_request_set_cursor(struct wl_listener *listener, void *data) {
	/* This event is raised by the seat when a client provides a cursor
	 * image */
	struct wlr_seat_pointer_request_set_cursor_event *event = data;
	/* If we're "grabbing" the cursor, don't use the client's image, we will
	 * restore it after "grabbing" sending a leave event, followed by a
	 * enter event, which will result in the client requesting set the
	 * cursor surface
	 */
	if (server.cursor_mode != CurNormal && server.cursor_mode != CurPressed)
		return;
	/* This can be sent by any client, so we check to make sure this one is
	 * actually has pointer focus first. If so, we can tell the cursor to
	 * use the provided surface as the cursor image. It will set the
	 * hardware cursor on the output that it's currently on and continue to
	 * do so as the cursor moves between outputs. */
	if (event->seat_client == server.seat->pointer_state.focused_client) {
		/* Clear previous surface destroy listener if any */
		if (last_cursor.surface &&
			server.last_cursor_surface_destroy_listener.link.prev != NULL)
			wl_list_remove(&server.last_cursor_surface_destroy_listener.link);

		last_cursor.shape = 0;
		last_cursor.surface = event->surface;
		last_cursor.hotspot_x = event->hotspot_x;
		last_cursor.hotspot_y = event->hotspot_y;

		/* Track surface destruction to avoid dangling pointer */
		if (event->surface)
			wl_signal_add(&event->surface->events.destroy,
						  &server.last_cursor_surface_destroy_listener);
		last_cursor.valid = true;

		/* While the resize strip owns the cursor keep showing it; the
		 * remembered image is put back when the strip is left. */
		if (!server.cursor_hidden && !server.hover_resize_edge &&
			!cursor_shake_is_big())
			wlr_cursor_set_surface(server.cursor, event->surface,
								   event->hotspot_x, event->hotspot_y);
	}
}

void handle_start_drag(struct wl_listener *listener, void *data) {
	struct wlr_drag *drag = data;
	if (!drag->icon)
		return;

	drag->icon->data =
		&wlr_scene_drag_icon_create(server.drag_icon, drag->icon)->node;
	LISTEN_STATIC(&drag->icon->events.destroy, handle_drag_icon_destroy);
}

/* The pointer is back to normal size after a shake (A1): the app's cursor,
 * or the border's, as before. */
void pointer_shake_restore_cursor(void) {
	if (server.cursor_hidden) {
		wlr_cursor_unset_image(server.cursor);
		return;
	}
	pointer_restore_client_cursor();
	/* A border under the pointer puts its resize cursor back. */
	pointer_process_motion(0, NULL, 0, 0, 0, 0);
}

void pointer_cursor_activity(void) {
	wl_event_source_timer_update(server.hide_cursor_source,
								 config.cursor_hide_timeout * 1000);

	if (!server.cursor_hidden)
		return;

	server.cursor_hidden = false;

	pointer_restore_client_cursor();
}

int32_t pointer_hide_cursor(void *data) {
	wlr_cursor_unset_image(server.cursor);
	server.cursor_hidden = true;
	return 1;
}

void pointer_warp_to_client(const Client *c) {
	if (INSIDEMON(c)) {
		wlr_cursor_warp_closest(server.cursor, NULL,
								c->geom.x + c->geom.width / 2.0,
								c->geom.y + c->geom.height / 2.0);
		pointer_process_motion(0, NULL, 0, 0, 0, 0);
	}
}

void pointer_warp_to_monitor(Monitor *m) {
	wlr_cursor_warp_closest(server.cursor, NULL, m->w.x + m->w.width / 2.0,
							m->w.y + m->w.height / 2.0);
	wlr_cursor_set_xcursor(server.cursor, server.cursor_manager, "default");
	pointer_cursor_activity();
}

void handle_new_virtual_pointer(struct wl_listener *listener, void *data) {
	struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
	struct wlr_input_device *device = &event->new_pointer->pointer.base;

	seat_device_add(device);
	wlr_cursor_attach_input_device(server.cursor, device);
	if (event->suggested_output)
		wlr_cursor_map_input_to_output(server.cursor, device,
									   event->suggested_output);

	pointer_cursor_activity();
}
static Client *group_bar_action_client(MangoBarDecoration *bar, int32_t button) {
	if (!bar || !bar->node_data)
		return NULL;
	Client *c = bar->node_data;
	/* The small close button belongs to its own segment/tab; min and max
	 * act on the focused member of the strip. */
	if (button == 2)
		return c;
	if (client_is_group_member(c)) {
		Client *focused = client_group_focused(client_group_head(c));
		if (focused)
			return focused;
	}
	return c;
}

static void group_bar_fire_button(MangoBarDecoration *bar, int32_t button) {
	Client *c = group_bar_action_client(bar, button);
	if (!c || c->iskilling)
		return;
	Arg arg = {.tc = c};
	switch (button) {
	case 0:
		minimize_window(&arg);
		break;
	case 1:
		toggle_maximize_screen(&arg);
		break;
	case 2:
		pending_kill_client(c);
		break;
	}
}

bool pointer_process_button_press(struct wlr_pointer_button_event *event) {
	uint32_t mods;
	Client *c = NULL;
	LayerSurface *l = NULL;
	MangoBarDecoration *bar = NULL;
	struct wlr_surface *surface;
	struct wlr_surface *wsov_layer_surface = NULL;
	double wsov_layer_sx = 0, wsov_layer_sy = 0;
	bool wsov_layer_hit;
	bool route_to_wsov_layer;
	int32_t ji;
	const MouseBinding *m;
	struct wlr_surface *old_pointer_focus_surface =
		server.seat->pointer_state.focused_surface;

	pointer_cursor_activity();
	wlr_idle_notifier_v1_notify_activity(server.idle_notifier, server.seat);

	if (event->pointer && check_trackpad_disabled(event->pointer)) {
		return true;
	}

	if (trackpad_gesture_drag_active()) {
		return true;
	}

	/* A click is the pointer choosing a window: no focus hold survives it. */
	focus_hold_clear();

	keyboard_cancel_pending_release_bind();
	Monitor *pointer_mon = monitor_at_point(server.cursor->x, server.cursor->y);
	bool wsov_active = workspace_overview_pointer_is_pressed() ||
					   workspace_overview_is_active_on(pointer_mon);

	/* Gimbal (O4a): any press hides a bar's tag preview. */
	if (event->state == WL_POINTER_BUTTON_STATE_PRESSED)
		tag_preview_hide();

	switch (event->state) {
	case WL_POINTER_BUTTON_STATE_PRESSED:
		/* An interactive move/resize owns the pointer until its initiating
		 * button is released. Do not let another button replace CurMove/
		 * CurResize with CurPressed. */
		if (server.cursor_mode == CurMove || server.cursor_mode == CurResize)
			return true;
		server.cursor_mode = CurPressed;
		wsov_layer_hit = pointer_wsov_direct_layer_at(
			server.cursor->x, server.cursor->y, &wsov_layer_surface,
			&wsov_layer_sx, &wsov_layer_sy);
		wsov_direct_layer_pointer_pressed = wsov_layer_hit;
		if (!server.session_locked && wsov_active && !wsov_layer_hit) {
			pointer_focus(NULL, NULL, 0, 0, 0);
			return workspace_overview_handle_button(event);
		}
		if (wsov_layer_hit)
			pointer_focus(NULL, wsov_layer_surface, wsov_layer_sx,
						  wsov_layer_sy, 0);

		set_selected_monitor(
			monitor_at_point(server.cursor->x, server.cursor->y));
		if (server.session_locked)
			break;

		if (window_menu_handle_button(event->button, true))
			return true;

		if (switcher_is_active() &&
			(event->button == BTN_LEFT || event->button == BTN_RIGHT)) {
			Client *switcher_c =
				switcher_client_at(server.cursor->x, server.cursor->y);
			if (!switcher_c)
				switcher_close();
			else if (event->button == BTN_LEFT)
				switcher_commit_client(switcher_c);
			else
				pending_kill_client(switcher_c);
			mango_seat_pointer_notify_clear_focus(server.seat);
			return true;
		}

		node_at_point(server.cursor->x, server.cursor->y, &surface, NULL, NULL,
					  &bar, NULL, NULL);
		if (toplevel_from_wlr_surface(surface, &c, &l) >= 0) {
			if (server.seat->pointer_state.button_count == 0)
				press_on_border = c && pointer_on_border(c);
			if (c && c->scene && c->scene->node.enabled && c->mon &&
				!c->mon->isoverview && VISIBLEON(c, c->mon) &&
				(!client_is_unmanaged(c) || client_wants_focus(c)))
				client_focus(c, (FocusOpts){.lift = true});

			if (surface != old_pointer_focus_surface) {
				mango_seat_pointer_notify_clear_focus(server.seat);
				pointer_process_motion(0, NULL, 0, 0, 0, 0);
			}

			// Focuses the layer that requests interactive focus, but must not
			// steal focus from an exclusive-focus layer.
			// Skip it when the layer surface already has keyboard focus:
			// layer_focus() clears the keyboard focus first, so the client
			// would get wl_keyboard.leave + enter for the same surface on
			// every click. GTK3 treats that leave as a lost grab and closes
			// its popovers (a popover over a popover never gets the click).
			if (l && !server.exclusive_focus &&
				l->layer_surface->current.keyboard_interactive ==
					ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
				server.seat->keyboard_state.focused_surface !=
					l->layer_surface->surface) {
				layer_focus(l);
			}
		}

		// In overview mode, left click jumps and right click closes windows.
		if (server.selected_monitor && server.selected_monitor->isoverview &&
			event->button == BTN_LEFT && c) {
			toggle_overview(&(Arg){.tc = c});
			return true;
		}

		if (server.selected_monitor && server.selected_monitor->isoverview &&
			event->button == BTN_RIGHT && c) {
			pending_kill_client(c);
			return true;
		}

		if (bar && !bar->is_tab && bar->node_data &&
			event->button == BTN_LEFT) {
			Client *tc = bar->node_data;
			double lx = server.cursor->x - bar->scene->node.x;
			double ly = server.cursor->y - bar->scene->node.y;
			int32_t button = mango_bar_decoration_button_at(bar, lx, ly);

			if (button >= 0) {
				/* A button never starts a drag or a double-click. */
				client_group_bar_hold(tc);
				server.group_bar_pressed_bar = bar;
				server.group_bar_pressed_button = button;
				server.group_bar_last_click_bar = NULL;
				mango_bar_decoration_set_hover_button(bar, button);
				mango_bar_decoration_set_pressed_button(bar, button);
				return true;
			}

			client_handle_decorate_click(bar);

			uint32_t now = get_now_in_ms();
			bool double_click =
				server.group_bar_last_click_bar == bar &&
				now >= server.group_bar_last_click_ms &&
				now - server.group_bar_last_click_ms <=
					(uint32_t)config.group_bar_double_click_ms &&
				fabs(server.cursor->x - server.group_bar_last_click_x) <= 5.0 &&
				fabs(server.cursor->y - server.group_bar_last_click_y) <= 5.0;

			client_group_bar_hold(tc);

			if (double_click) {
				/* The member whose tab was double-clicked. */
				toggle_maximize_screen(&(Arg){.tc = tc});
				server.group_bar_last_click_bar = NULL;
				server.group_bar_double_click_suppress = true;
				return true;
			}

			server.group_bar_last_click_bar = bar;
			server.group_bar_last_click_ms = now;
			server.group_bar_last_click_x = server.cursor->x;
			server.group_bar_last_click_y = server.cursor->y;

			if (!tc->isfullscreen && !client_is_unmanaged(tc)) {
				server.group_bar_drag_pending = true;
				server.group_bar_drag_client = tc;
				server.group_bar_drag_x = server.cursor->x;
				server.group_bar_drag_y = server.cursor->y;
			}
			return true;
		}

		/* Optionally close the clicked tab with a right click. */
		if (bar && bar->is_tab && bar->node_data &&
			event->button == BTN_RIGHT && config.monocle_right_button_close) {
			pending_kill_client((Client *)bar->node_data);
			return true;
		}

		/* Right-press on a title bar. Without movement this opens the
		 * window menu on release; after 5 px it moves the whole group.
		 * Tab strips keep their old right-click behaviour below. */
		if (bar && !bar->is_tab && bar->node_data &&
			event->button == BTN_RIGHT &&
			!CLEANMASK(keyboard_hard_modifiers())) {
			Client *tc = (Client *)bar->node_data;
			/* Select the pressed tab first, so a click on a non-shown
			 * segment opens the menu for that member and a drag starts
			 * on it (it becomes the group's shown member). */
			client_handle_decorate_click(bar);
			client_group_bar_hold(tc);
			server.group_bar_menu_pending = true;
			server.group_bar_menu_client = tc;
			server.group_bar_menu_x = server.cursor->x;
			server.group_bar_menu_y = server.cursor->y;
			server.group_bar_drag_pending = true;
			server.group_bar_drag_client = tc;
			server.group_bar_drag_x = server.cursor->x;
			server.group_bar_drag_y = server.cursor->y;
			server.group_bar_drag_whole_group = true;
			server.group_bar_last_click_bar = NULL;
			return true;
		}

		/* Right-click on a tab strip: window menu for that window. */
		if (bar && bar->is_tab && bar->node_data &&
			event->button == BTN_RIGHT &&
			!CLEANMASK(keyboard_hard_modifiers())) {
			Client *tc = (Client *)bar->node_data;
			client_group_bar_hold(tc);
			window_menu_open(tc, server.cursor->x, server.cursor->y);
			return true;
		}

		// handle click on tile node
		client_handle_decorate_click(bar);

		mods = keyboard_hard_modifiers();

		for (ji = 0; ji < config.mouse_bindings_count; ji++) {
			m = &config.mouse_bindings[ji];

			if ((m->iscommonmode ||
				 (m->isdefaultmode && server.key_mode.isdefault) ||
				 (strcmp(server.key_mode.mode, m->mode) == 0)) &&
				CLEANMASK(mods) == CLEANMASK(m->mod) &&
				event->button == m->button && m->func) {
				m->func(&m->arg);
				if (server.cursor_mode == CurMove ||
					server.cursor_mode == CurResize)
					server.grab_button = event->button;
				return true;
			}
		}

		/* Right-click on a window's border: window menu for that window. */
		if (event->button == BTN_RIGHT && c && !bar &&
			pointer_on_client_border(c, server.cursor->x, server.cursor->y)) {
			window_menu_open(c, server.cursor->x, server.cursor->y);
			return true;
		}

		/* Don't send the press to the surface that a bar/tab click switched
		 * to. The seat drops its release too, so the client never sees a
		 * click. */
		if (bar)
			return true;

		if (event->button == BTN_LEFT && c && !bar &&
			config.enable_border_resize) {
			uint32_t edge = client_resize_edge_at(c, surface, server.cursor->x,
												  server.cursor->y);
			if (edge &&
				pointer_begin_move_resize(c, CurResize, server.cursor->x,
										  server.cursor->y, edge)) {
				server.grab_button = event->button;
				return true;
			}
		}
		break;
	case WL_POINTER_BUTTON_STATE_RELEASED: {
		if ((server.cursor_mode == CurMove ||
			 server.cursor_mode == CurResize) &&
			server.grab_button && event->button != server.grab_button)
			return true;
		route_to_wsov_layer = wsov_direct_layer_pointer_pressed;
		wsov_direct_layer_pointer_pressed = false;
		/* Gimbal (O4a r1): a move released on a bar's workspace number
		 * goes to that tag. Anywhere else on the bar it is a normal drop
		 * (a `traditional` top zone sits under the bar). */
		if (server.cursor_mode == CurMove && server.grab_client &&
			server.drag_target_tag &&
			!workspace_overview_is_active_on(
				monitor_at_point(server.cursor->x, server.cursor->y)) &&
			pointer_bar_layer_at(server.cursor->x, server.cursor->y, NULL, NULL,
								 NULL, NULL) &&
			pointer_end_move_on_bar())
			return true;
		if (server.cursor_mode == CurMove && server.grab_client &&
			workspace_overview_handle_normal_drag_release(
				server.grab_client, server.cursor->x, server.cursor->y))
			return true;
		if (server.cursor_mode == CurMove && server.grab_client &&
			workspace_overview_is_active_on(
				monitor_at_point(server.cursor->x, server.cursor->y))) {
			pointer_end_grab_client(true);
			return true;
		}
		if (!server.session_locked && wsov_active && !route_to_wsov_layer)
			return workspace_overview_handle_button(event);

		Client *bar_click_client = server.group_bar_drag_client;
		MangoBarDecoration *pressed_bar = server.group_bar_pressed_bar;
		int32_t pressed_button = server.group_bar_pressed_button;
		bool menu_pending = server.group_bar_menu_pending;
		Client *menu_client = server.group_bar_menu_client;
		double menu_x = server.group_bar_menu_x;
		double menu_y = server.group_bar_menu_y;
		server.group_bar_pressed_bar = NULL;
		server.group_bar_pressed_button = -1;
		server.group_bar_menu_pending = false;
		server.group_bar_menu_client = NULL;

		if (server.group_bar_double_click_suppress) {
			server.group_bar_double_click_suppress = false;
			server.group_bar_drag_pending = false;
			server.group_bar_drag_client = NULL;
			server.group_bar_drag_whole_group = false;
			server.group_bar_last_click_bar = NULL;
			server.cursor_mode = CurNormal;
			return true;
		}

		/* A right-press that never became a drag now opens the menu, at
		 * the position of the press, for the window whose bar it was. */
		if (menu_pending) {
			server.group_bar_drag_pending = false;
			server.group_bar_drag_client = NULL;
			server.group_bar_drag_whole_group = false;
			server.cursor_mode = CurNormal;
			if (menu_client && !menu_client->iskilling)
				window_menu_open(menu_client, menu_x, menu_y);
			else if (bar_click_client)
				client_group_bar_schedule_hide(bar_click_client);
			return true;
		}

		if (pressed_bar) {
			/* A button press never started a drag; do not leave a stale
			 * pending drag behind that would keep the strip held. */
			server.group_bar_drag_pending = false;
			server.group_bar_drag_client = NULL;
			double lx = server.cursor->x - pressed_bar->scene->node.x;
			double ly = server.cursor->y - pressed_bar->scene->node.y;
			bool over = mango_bar_decoration_button_at(pressed_bar, lx, ly) ==
						pressed_button;
			mango_bar_decoration_set_pressed_button(pressed_bar, -1);
			mango_bar_decoration_set_hover_button(pressed_bar, -1);
			server.group_bar_hover = NULL;
			server.group_bar_hover_button = -1;
			if (over)
				group_bar_fire_button(pressed_bar, pressed_button);
			if (pressed_bar->node_data)
				client_group_bar_schedule_hide(pressed_bar->node_data);
			/* The bar consumed this click; it never became a client press.
			 * Leaving CurPressed here would keep the X11 "measure from the
			 * focused surface" path armed during the close this button
			 * just started, after the client's scene tree is destroyed. */
			server.cursor_mode = CurNormal;
			return true;
		}

		server.group_bar_drag_pending = false;
		server.group_bar_drag_client = NULL;
		server.group_bar_drag_whole_group = false;
		if (bar_click_client)
			client_group_bar_schedule_hide(bar_click_client);
		if (server.cursor_mode == CurMove && server.grab_client) {
			Client *jc = server.grab_client;
			/* A bar drag begins after 5 px; a Super+drag may release just
			 * after crossing the same threshold. Settle a pending restore. */
			if (server.grab_unmaximize_pending) {
				double ddx = server.cursor->x - server.grab_pointer_x;
				double ddy = server.cursor->y - server.grab_pointer_y;
				if (jc->drag_from_bar || ddx * ddx + ddy * ddy >= 25.0)
					group_drop_unmaximize(jc);
				else
					server.grab_unmaximize_pending = false;
			}

			Client *target = server.group_drop_armed
								 ? client_at_point_ignoring(
									   server.cursor->x, server.cursor->y, jc)
								 : NULL;
			if (target && target == server.group_drop_candidate) {
				pointer_group_drop_cancel();
				client_drag_card_finish(jc);
				server.grab_client = NULL;
				server.grab_button = 0;
				server.cursor_mode = CurNormal;
				server.start_drag_window = false;
				jc->drag_to_tile = false;
				jc->drag_from_bar = false;
				group_drop_hide_previews();
				traditional_hide_previews(NULL);
				client_group_join(jc, target);
				/* A hidden candidate bar comes back for the joined strip,
				 * then follows the normal autohide timer. */
				client_group_bar_set_shown(target, true, true);
				client_group_bar_schedule_hide(target);
				mango_seat_pointer_clear_focus(server.seat);
				return true;
			}
			pointer_group_drop_cancel();
		}
		/* If you released any buttons, we exit interactive move/resize mode. */
		if (!server.session_locked && server.cursor_mode != CurNormal &&
			server.cursor_mode != CurPressed) {
			pointer_end_grab_client(true);
			return true;
		} else {
			server.cursor_mode = CurNormal;
		}
		break;
	}
	}
	/* If the event wasn't handled by the compositor, return false */
	return false;
}
