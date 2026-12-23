/*
 * S1: room app isolation — per-client global filter and clipboard rule.
 *
 * See include/mango/manage/room.h for the overview. The tables below are
 * the closed-when-in-doubt list from the brief: a name in neither list is
 * hidden from an On room, and logged once so a new Mango release can't
 * quietly open a hole.
 */
#include "mango/manage/room.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/ipc/ipc.h"
#include "mango/manage/client.h"
#include "mango/manage/misc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/xwayland.h>

/* ---------- The tables ---------- */

/* Open: what a normal window needs. A room app that's On sees these plus
 * its allowed groups. Keep in sync with the brief, part 2. */
static const char *const room_open_globals[] = {
	"wl_compositor",
	"wl_subcompositor",
	"wl_shm",
	"wl_seat",
	"wl_output",
	"wl_data_device_manager",
	"wl_drm",
	"wl_fixes",
	"zwp_linux_dmabuf_v1",
	"wp_linux_drm_syncobj_manager_v1",
	"wp_drm_lease_device_v1",
	"wp_presentation",
	"wp_viewporter",
	"zwlr_layer_shell_v1", /* drawing over windows: Kyle's decision, Dec 23 */
	"wp_fractional_scale_manager_v1",
	"wp_single_pixel_buffer_manager_v1",
	"wp_alpha_modifier_v1",
	"wp_color_manager_v1",
	"wp_color_representation_manager_v1",
	"wp_tearing_control_manager_v1",
	"wp_cursor_shape_manager_v1",
	"xdg_wm_base",
	"xdg_activation_v1",
	"zxdg_decoration_manager_v1",
	"org_kde_kwin_server_decoration_manager",
	"zxdg_output_manager_v1",
	"zxdg_exporter_v1",
	"zxdg_exporter_v2",
	"zxdg_importer_v1",
	"zxdg_importer_v2",
	"zwp_text_input_manager_v3",
	"zwp_primary_selection_device_manager_v1", /* still under disable_middle_paste */
	"zwp_idle_inhibit_manager_v1",
	"ext_idle_notifier_v1",
	"zwp_keyboard_shortcuts_inhibit_manager_v1",
	"zwp_pointer_constraints_v1",
	"zwp_relative_pointer_manager_v1",
	"zwp_pointer_gestures_v1",
	"zwp_tablet_manager_v2",
	/* Both clipboard managers stay visible; the read rule is in part 3. */
	"zwlr_data_control_manager_v1",
	"ext_data_control_manager_v1",
	NULL,
};

/* Typing group: hidden from an On room app that didn't get the word. */
static const char *const room_typing_globals[] = {
	"zwp_virtual_keyboard_manager_v1",
	"zwlr_virtual_pointer_manager_v1",
	"zwp_input_method_manager_v2", /* it can also read what's typed */
	NULL,
};

/* Screen group: hidden from an On room app that didn't get the word. */
static const char *const room_screen_globals[] = {
	"zwlr_screencopy_manager_v1",
	"ext_image_copy_capture_manager_v1",
	"ext_output_image_capture_source_manager_v1",
	"ext_foreign_toplevel_image_capture_source_manager_v1",
	"zwlr_export_dmabuf_manager_v1",
	"ext_foreign_toplevel_list_v1", /* names of your windows */
	"zwlr_foreign_toplevel_manager_v1", /* and can activate or close them */
	NULL,
};

/* Never, no Allow: hidden from an On room, whatever the words. */
static const char *const room_never_globals[] = {
	"ext_session_lock_manager_v1",
	"zwlr_output_manager_v1",
	"zwlr_output_power_manager_v1",
	"zwlr_gamma_control_manager_v1",
	"ext_workspace_manager_v1",
	"xwayland_shell_v1",
	NULL,
};

/* Resource interfaces that count as use of a group, for the Recording
 * usage report (brief part 5). */
struct room_usage_resource {
	const char *interface;
	enum room_group group;
};

static const struct room_usage_resource room_usage_resources[] = {
	{"zwp_virtual_keyboard_v1", ROOM_GROUP_TYPING},
	{"zwlr_virtual_pointer_v1", ROOM_GROUP_TYPING},
	{"zwp_input_method_v2", ROOM_GROUP_TYPING},
	{"zwlr_screencopy_frame_v1", ROOM_GROUP_SCREEN},
	{"ext_image_copy_capture_session_v1", ROOM_GROUP_SCREEN},
	{"zwlr_export_dmabuf_frame_v1", ROOM_GROUP_SCREEN},
	{"zwlr_foreign_toplevel_manager_v1", ROOM_GROUP_SCREEN},
	{"ext_foreign_toplevel_list_v1", ROOM_GROUP_SCREEN},
};

/* ---------- Sorting check ---------- */

static bool name_in_list(const char *const *list, const char *name) {
	for (size_t i = 0; list[i]; i++) {
		if (strcmp(list[i], name) == 0)
			return true;
	}
	return false;
}

static bool name_in_any_group(const char *name) {
	return name_in_list(room_typing_globals, name) ||
		   name_in_list(room_screen_globals, name) ||
		   name_in_list(room_never_globals, name);
}

/* Log every global the filter sees that is in neither list, once per name.
 * Checked for every client the filter sees, so the desktop's own programs
 * trigger it right away (F9). The security-context manager is handled
 * separately in the filter (hidden from every marked client), so it's not
 * "unsorted". */
static void room_sort_check(const char *name) {
	static char logged[128][256];
	static size_t logged_count = 0;
	if (strcmp(name, "wp_security_context_manager_v1") == 0)
		return; /* handled separately, not unsorted */
	if (name_in_list(room_open_globals, name) || name_in_any_group(name))
		return;

	for (size_t i = 0; i < logged_count; i++) {
		if (strcmp(logged[i], name) == 0)
			return;
	}
	if (logged_count < 128) {
		snprintf(logged[logged_count], sizeof(logged[logged_count]), "%s",
				 name);
		logged_count++;
	}
	mango_error(true, WLR_ERROR, "not sorted for rooms: %s", name);
}

/* ---------- Mark lookup ---------- */

/* Look up the security context words for a client, or NULL. Safe when the
 * manager is NULL (F11). */
const struct wlr_security_context_v1_state *room_lookup_mark(
	struct wl_client *client) {
	if (!server.room_manager)
		return NULL;
	return wlr_security_context_manager_v1_lookup_client(server.room_manager,
													 client);
}

/* True when the client has any security context mark, whatever the engine
 * (F8). */
bool room_client_has_mark(struct wl_client *client) {
	return room_lookup_mark(client) != NULL;
}

/* ---------- Per-client policy ---------- */

static void handle_resource_created(struct wl_listener *listener, void *data);

static void handle_room_policy_destroy(struct wl_listener *listener,
									   void *data) {
	struct RoomPolicy *policy;
	policy = wl_container_of(listener, policy, destroy);
	wl_list_remove(&policy->destroy.link);
	/* F7: remove the resource listener when the client goes. */
	if (policy->resource_listener) {
		wl_list_remove(&policy->resource_listener->link);
		free(policy->resource_listener);
	}
	free(policy->engine);
	free(policy->app);
	free(policy->instance);
	free(policy);
}

/* Parse the instance word: "PID/on/WORDS" or "PID/recording/".
 * Returns false when it can't be read; the caller then treats the client as
 * On with nothing allowed. (F2: "recording" has 9 letters.) */
static bool parse_instance(const char *instance, bool *recording,
						   uint32_t *allow) {
	*recording = false;
	*allow = ROOM_GROUP_NONE;
	if (!instance)
		return false;

	const char *slash1 = strchr(instance, '/');
	if (!slash1)
		return false;
	const char *mode = slash1 + 1;
	const char *slash2 = strchr(mode, '/');
	if (!slash2)
		return false;

	size_t mode_len = (size_t)(slash2 - mode);
	if (mode_len == 2 && strncmp(mode, "on", 2) == 0) {
		/* "on" */
	} else if (mode_len == 9 && strncmp(mode, "recording", 9) == 0) {
		*recording = true;
	} else {
		return false;
	}

	if (*recording) {
		/* Recording blocks nothing; the words after the second slash are
		 * not used. */
		return true;
	}

	/* On: WORDS is what the person allowed, joined with '+'. */
	const char *words = slash2 + 1;
	if (*words == '\0')
		return true; /* empty is normal: 4711/on/ */

	char *copy = strdup(words);
	if (!copy)
		return false;
	char *saveptr = NULL;
	for (char *tok = strtok_r(copy, "+", &saveptr); tok;
		 tok = strtok_r(NULL, "+", &saveptr)) {
		if (strcmp(tok, "typing") == 0)
			*allow |= ROOM_GROUP_TYPING;
		else if (strcmp(tok, "screen") == 0)
			*allow |= ROOM_GROUP_SCREEN;
		else if (strcmp(tok, "clipboard") == 0)
			*allow |= ROOM_GROUP_CLIPBOARD;
		/* A word Mango doesn't know is ignored. */
	}
	free(copy);
	return true;
}

struct RoomPolicy *room_policy_for_client(struct wl_client *client) {
	struct wl_listener *listener = wl_client_get_destroy_listener(
		client, handle_room_policy_destroy);
	if (listener) {
		struct RoomPolicy *policy;
		return wl_container_of(listener, policy, destroy);
	}

	struct RoomPolicy *policy = calloc(1, sizeof(*policy));
	if (!policy)
		return NULL;
	policy->destroy.notify = handle_room_policy_destroy;
	wl_client_add_destroy_listener(client, &policy->destroy);

	/* Look up the security context words. Each word can be NULL. */
	const struct wlr_security_context_v1_state *state =
		room_lookup_mark(client);
	if (!state || !state->sandbox_engine ||
		strcmp(state->sandbox_engine, ROOM_ENGINE) != 0) {
		/* Not our engine (ordinary client, or Flatpak). Unmarked as far
		 * as the room filter is concerned. */
		policy->marked = false;
		return policy;
	}

	policy->marked = true;
	policy->engine = state->sandbox_engine ? strdup(state->sandbox_engine)
									   : NULL;
	policy->app = state->app_id ? strdup(state->app_id) : NULL;
	policy->instance =
		state->instance_id ? strdup(state->instance_id) : NULL;

	bool recording = false;
	uint32_t allow = ROOM_GROUP_NONE;
	if (!parse_instance(policy->instance, &recording, &allow)) {
		/* An instance it can't read means On with nothing allowed. */
		policy->recording = false;
		policy->allow = ROOM_GROUP_NONE;
	} else {
		policy->recording = recording;
		policy->allow = allow;
	}

	/* For Recording clients only: watch resource creation so we can report
	 * what the app used (F7: the listener is owned by the policy). */
	if (policy->recording) {
		policy->resource_listener = calloc(1, sizeof(struct wl_listener));
		if (policy->resource_listener) {
			policy->resource_listener->notify = handle_resource_created;
			wl_client_add_resource_created_listener(client,
													policy->resource_listener);
		}
	}
	return policy;
}

static void handle_resource_created(struct wl_listener *listener, void *data) {
	struct wl_resource *resource = data;
	if (!resource)
		return;
	const char *class = wl_resource_get_class(resource);
	if (!class)
		return;
	struct wl_client *client = wl_resource_get_client(resource);
	if (client)
		room_note_resource_created(client, class);
}

bool room_client_is_marked(struct wl_client *client) {
	struct RoomPolicy *policy = room_policy_for_client(client);
	return policy && policy->marked;
}

/* ---------- The global filter ---------- */

/* Group a name belongs to, or ROOM_GROUP_NONE when it's open / never. */
static enum room_group group_of(const char *name) {
	if (name_in_list(room_typing_globals, name))
		return ROOM_GROUP_TYPING;
	if (name_in_list(room_screen_globals, name))
		return ROOM_GROUP_SCREEN;
	return ROOM_GROUP_NONE;
}

bool room_global_filter(const struct wl_client *client,
						const struct wl_global *global, void *data) {
	if (client == NULL)
		return true;

	const struct wl_interface *interface = wl_global_get_interface(global);
	if (interface == NULL)
		return true;
	const char *name = interface->name;

	/* F9: check the name for every client the filter sees, once per name. */
	room_sort_check(name);

	/* F8: the security-context manager is hidden from every marked client,
	 * whatever the engine, including one without an engine. */
	if (strcmp(name, "wp_security_context_manager_v1") == 0) {
		return !room_client_has_mark((struct wl_client *)client);
	}

	struct RoomPolicy *policy = room_policy_for_client((struct wl_client *)client);
	if (!policy) {
		/* F11: if the policy can't be allocated, look the words up
		 * without it. A client of our engine counts as On with nothing
		 * allowed. */
		const struct wlr_security_context_v1_state *state =
			room_lookup_mark((struct wl_client *)client);
		if (state && state->sandbox_engine &&
			strcmp(state->sandbox_engine, ROOM_ENGINE) == 0) {
			/* Our engine, no policy: On with nothing allowed. */
			if (name_in_list(room_never_globals, name))
				return false;
			if (name_in_list(room_open_globals, name))
				return true;
			return false; /* closed when in doubt */
		}
		return true;
	}

	if (!policy->marked) {
		/* Not our engine (ordinary client, or Flatpak): everything as
		 * today. The security-context manager is already handled above. */
		return true;
	}

	/* Marked by our engine. */
	if (policy->recording) {
		/* Recording: everything but the security-context manager
		 * (already handled above). */
		return true;
	}

	/* On. */
	if (name_in_list(room_never_globals, name))
		return false;

	if (name_in_list(room_open_globals, name))
		return true;

	enum room_group group = group_of(name);
	if (group == ROOM_GROUP_NONE) {
		/* A name in neither list is hidden (F9 already logged it). */
		return false;
	}

	return (policy->allow & group) != 0;
}

/* ---------- Clipboard rule ---------- */

/* F1: who copied last, per selection kind. Tied to the SOURCE, not the
 * client: keeps the source, copied engine/app words, and a listener on the
 * source's destroy signal that clears it. A read counts as its own only if
 * that source is still the seat's selection_source (or
 * primary_selection_source). */
struct RoomCopied {
	void *source;
	char engine[128];
	char app[128];
	struct wl_listener destroy;
};

static struct RoomCopied room_copied_slot[2]; /* [0]=clipboard, [1]=primary */

static void room_copied_gone(struct wl_listener *listener, void *data) {
	int i = (listener == &room_copied_slot[1].destroy) ? 1 : 0;
	wl_list_remove(&room_copied_slot[i].destroy.link);
	room_copied_slot[i].source = NULL;
}

void room_copied(struct wl_client *client, void *source,
				 struct wl_signal *destroyed, bool primary) {
	int i = primary ? 1 : 0;
	if (room_copied_slot[i].source)
		room_copied_gone(&room_copied_slot[i].destroy, NULL);

	const struct wlr_security_context_v1_state *who = room_lookup_mark(client);
	if (!who || !who->sandbox_engine || !who->app_id)
		return; /* not a room app: nothing to note */

	room_copied_slot[i].source = source;
	snprintf(room_copied_slot[i].engine,
			 sizeof(room_copied_slot[i].engine), "%s", who->sandbox_engine);
	snprintf(room_copied_slot[i].app, sizeof(room_copied_slot[i].app), "%s",
			 who->app_id);
	room_copied_slot[i].destroy.notify = room_copied_gone;
	wl_signal_add(destroyed, &room_copied_slot[i].destroy);
}

void room_copied_ordinary(void *source, struct wl_signal *destroyed,
						  uint32_t serial, bool primary) {
	if (!source || !server.seat)
		return;
	int i = primary ? 1 : 0;
	if (room_copied_slot[i].source == source)
		return; /* already noted through the manager */
	/* It was the window in front when that window's client got the
	 * serial. */
	struct wlr_seat_client *front = server.seat->keyboard_state.focused_client;
	if (front && wlr_seat_client_validate_event_serial(front, serial))
		room_copied(front->client, source, destroyed, primary);
}

static bool copied_matches(struct wl_client *asking, bool primary) {
	int i = primary ? 1 : 0;
	void *now = primary ? (void *)server.seat->primary_selection_source
						: (void *)server.seat->selection_source;
	if (!now || room_copied_slot[i].source != now)
		return false; /* the source is gone or replaced */

	const struct wlr_security_context_v1_state *who = room_lookup_mark(asking);
	if (!who || !who->sandbox_engine || !who->app_id)
		return false;
	if (strcmp(who->sandbox_engine, room_copied_slot[i].engine) != 0)
		return false;
	if (strcmp(who->app_id, room_copied_slot[i].app) != 0)
		return false;
	return true;
}

static bool same_word(const char *a, const char *b) {
	return a && b ? strcmp(a, b) == 0 : a == b;
}

/* The client that owns the focused surface, if any. */
static struct wl_client *focused_client(void) {
	if (!server.seat)
		return NULL;
	struct wlr_surface *focused = server.seat->keyboard_state.focused_surface;
	if (!focused)
		return NULL;
	struct wl_resource *resource = focused->resource;
	if (!resource)
		return NULL;
	return wl_resource_get_client(resource);
}

/* Compare the marks (engine and app) of two clients. */
static bool same_room_mark(struct wl_client *a, struct wl_client *b) {
	if (!a || !b)
		return false;
	const struct wlr_security_context_v1_state *ma = room_lookup_mark(a);
	const struct wlr_security_context_v1_state *mb = room_lookup_mark(b);
	if (!ma || !mb || !ma->sandbox_engine || !mb->sandbox_engine ||
		!ma->app_id || !mb->app_id)
		return false;
	return same_word(ma->sandbox_engine, mb->sandbox_engine) &&
		   same_word(ma->app_id, mb->app_id);
}

/* F4: true when the asking process descends from the process of the window
 * in front, or shares its PID namespace (for a room app's own X11 window).
 * Only a window counts, not a layer surface — use
 * toplevel_from_wlr_surface() to tell them apart. */
static bool front_by_process(struct wlr_surface *front,
							 struct wl_client *asking) {
	if (!front || !asking)
		return false;

	/* Only a window counts, not a layer surface (F4). */
	Client *c = NULL;
	LayerSurface *l = NULL;
	int32_t type = toplevel_from_wlr_surface(front, &c, &l);
	if (type < 0 || !c)
		return false; /* layer surface or unknown: not a window */

	pid_t asking_pid = 0;
	wl_client_get_credentials(asking, &asking_pid, NULL, NULL);
	if (asking_pid <= 0)
		return false;

#ifdef XWAYLAND
	struct wlr_xwayland_surface *xsurface =
		wlr_xwayland_surface_try_from_wlr_surface(front);
	if (xsurface) {
		/* X11 window: use the window's own pid, not Xwayland's (F4). */
		pid_t front_pid = xsurface->pid;
		if (front_pid <= 0)
			return false;
		/* Same PID namespace (a room app's own X11 window)? */
		char a[64], b[64], x[128] = {0}, y[128] = {0};
		snprintf(a, sizeof(a), "/proc/%d/ns/pid", asking_pid);
		snprintf(b, sizeof(b), "/proc/%d/ns/pid", front_pid);
		if (readlink(a, x, sizeof(x) - 1) > 0 &&
			readlink(b, y, sizeof(y) - 1) > 0 && strcmp(x, y) == 0)
			return true;
		/* Or the asking process descends from the window's process
		 * (a program running inside an X11 terminal). */
		return is_descendant_process(front_pid, asking_pid) != 0;
	}
#endif

	/* Wayland window or terminal: the asking process descends from the
	 * window's process. */
	struct wl_client *front_client = wl_resource_get_client(front->resource);
	if (!front_client)
		return false;
	pid_t front_pid = 0;
	wl_client_get_credentials(front_client, &front_pid, NULL, NULL);
	if (front_pid <= 0)
		return false;
	return is_descendant_process(front_pid, asking_pid) != 0;
}

/* F3: the one-second allowance. Remember what was in front (its words and
 * process, not a pointer) and when it lost the keyboard; the seat's
 * keyboard_state.events.focus_change says when. Two slots: [0] is the
 * current front window, [1] is the previous one (recently lost). */
struct RoomFrontMemory {
	bool valid;
	char engine[128];
	char app[128];
	pid_t pid;
	uint32_t lost_at_ms; /* 0 = still in front */
};

static struct RoomFrontMemory room_front_mem[2];
static struct wl_listener room_focus_listener;
static bool room_focus_listener_added = false;

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void room_front_mem_set(struct RoomFrontMemory *mem,
							   struct wlr_surface *front,
							   struct wl_client *fc, uint32_t lost_at) {
	const struct wlr_security_context_v1_state *who = room_lookup_mark(fc);
	mem->valid = true;
	mem->lost_at_ms = lost_at;
	if (who && who->sandbox_engine && who->app_id) {
		snprintf(mem->engine, sizeof(mem->engine), "%s", who->sandbox_engine);
		snprintf(mem->app, sizeof(mem->app), "%s", who->app_id);
	} else {
		mem->engine[0] = '\0';
		mem->app[0] = '\0';
	}
	/* F3: for an X11 window use the window's own pid (xsurface->pid),
	 * not the Wayland client's credentials. */
	pid_t pid = 0;
#ifdef XWAYLAND
	struct wlr_xwayland_surface *xsurface =
		wlr_xwayland_surface_try_from_wlr_surface(front);
	if (xsurface)
		pid = xsurface->pid;
#endif
	if (pid <= 0)
		wl_client_get_credentials(fc, &pid, NULL, NULL);
	mem->pid = pid;
}

/* F4: only a window counts as "in front", not a layer surface. */
static bool front_is_window(struct wlr_surface *front) {
	Client *c = NULL;
	LayerSurface *l = NULL;
	int32_t type = toplevel_from_wlr_surface(front, &c, &l);
	return type >= 0 && c != NULL;
}

static void room_on_focus_change(struct wl_listener *listener, void *data) {
	struct wlr_seat *seat = server.seat;
	if (!seat)
		return;
	struct wlr_surface *front = seat->keyboard_state.focused_surface;
	uint32_t now = now_ms();
	/* Only rotate slot 0 into slot 1 when slot 0 actually holds a
	 * valid window. Two consecutive NULL/layer focus events must not
	 * overwrite the recently-lost window with an invalid one. */
	bool rotate = room_front_mem[0].valid;
	if (!front || !front_is_window(front)) {
		if (rotate) {
			room_front_mem[1] = room_front_mem[0];
			room_front_mem[1].lost_at_ms = now;
		}
		room_front_mem[0].valid = false;
		room_front_mem[0].lost_at_ms = now;
		return;
	}
	struct wl_resource *resource = front->resource;
	if (!resource)
		return;
	struct wl_client *fc = wl_resource_get_client(resource);
	if (!fc)
		return;
	/* Focus moved from one window to another: the previous front
	 * (slot 0) becomes the recently-lost one (slot 1), and the new
	 * front goes into slot 0. */
	if (rotate && room_front_mem[0].lost_at_ms == 0) {
		room_front_mem[1] = room_front_mem[0];
		room_front_mem[1].lost_at_ms = now;
	}
	room_front_mem_set(&room_front_mem[0], front, fc, 0);
}

/* Register the focus_change listener at seat setup, not lazily, so the
 * first switch away is never missed (F3). Called from main.c after the
 * seat is created. */
void room_seat_setup(void) {
	if (room_focus_listener_added || !server.seat)
		return;
	room_focus_listener_added = true;
	room_focus_listener.notify = room_on_focus_change;
	wl_signal_add(&server.seat->keyboard_state.events.focus_change,
				  &room_focus_listener);
}

/* True when the focused window was the asking room's own within the last
 * second (F3). Checks both the current front and the recently-lost one.
 * Uses the room mark and process descent — not PID namespace (the test
 * sandbox shares one namespace; only front_by_process() checks namespaces
 * for X11 windows). */
static bool front_within_last_second(struct wl_client *asking) {
	const struct wlr_security_context_v1_state *who = room_lookup_mark(asking);
	if (!who || !who->sandbox_engine || !who->app_id)
		return false;
	pid_t asking_pid = 0;
	wl_client_get_credentials(asking, &asking_pid, NULL, NULL);

	uint32_t now = now_ms();
	for (int i = 0; i < 2; i++) {
		struct RoomFrontMemory *mem = &room_front_mem[i];
		if (!mem->valid)
			continue;
		/* Slot 0 (current front) always counts; slot 1 (recently
		 * lost) counts within one second. */
		if (i == 1) {
			if (mem->lost_at_ms == 0)
				continue;
			if (now - mem->lost_at_ms > 1000)
				continue;
		}
		/* Same room mark? */
		if (mem->engine[0] &&
			strcmp(who->sandbox_engine, mem->engine) == 0 &&
			mem->app[0] && strcmp(who->app_id, mem->app) == 0)
			return true;
		/* Same process (terminal case)? */
		if (mem->pid > 0 && asking_pid > 0 &&
			is_descendant_process(mem->pid, asking_pid))
			return true;
	}
	return false;
}

/* The core rule: may this client read the clipboard right now? Returns
 * true when allowed. For Recording clients, reports a would-be refusal on
 * the watch (F5) but still gives the contents. */
static bool room_clipboard_rule(struct wl_client *asking,
								bool is_primary_selection,
								bool *would_refuse) {
	struct RoomPolicy *policy = room_policy_for_client(asking);
	*would_refuse = false;

	if (!policy) {
		/* F11: no policy — look the words up. Not our engine: allow. */
		const struct wlr_security_context_v1_state *state =
			room_lookup_mark(asking);
		if (!state || !state->sandbox_engine ||
			strcmp(state->sandbox_engine, ROOM_ENGINE) != 0)
			return true;
		/* Our engine, no policy: On with nothing allowed, but the
		 * focus and own-copy rules still apply. */
	}

	if (policy && !policy->marked) {
		/* Not a room app: as today. */
		return true;
	}

	bool recording = policy && policy->recording;
	bool clipboard_allowed = policy && (policy->allow & ROOM_GROUP_CLIPBOARD);

	/* Rules 1 and 2: focus and own-copy. These decide would_refuse. */
	bool ok = false;

	/* 1. Its own window is in front (has the keyboard), or was within the
	 * last second (F3). Pasting always happens there. */
	struct wlr_surface *front =
		server.seat ? server.seat->keyboard_state.focused_surface : NULL;
	if (front && front->resource) {
		struct wl_client *fc = wl_resource_get_client(front->resource);
		if (fc == asking || (fc && same_room_mark(asking, fc)) ||
			front_by_process(front, asking)) {
			ok = true;
		}
	}
	if (!ok && front_within_last_second(asking))
		ok = true;

	/* 2. It put them there itself (F1: tied to the source). */
	if (!ok && copied_matches(asking, is_primary_selection))
		ok = true;

	*would_refuse = !ok;

	if (recording) {
		/* F5: Recording blocks nothing, but report a would-be refusal
		 * on the watch (blocked:false), once per client (F6). Compute
		 * this BEFORE the recording shortcut forces the read through. */
		if (!ok && policy &&
			!(policy->usage_reported & ROOM_GROUP_CLIPBOARD)) {
			policy->usage_reported |= ROOM_GROUP_CLIPBOARD;
			room_watch_emit(policy->app ? policy->app : "",
					policy->instance ? policy->instance : "",
					"clipboard", false);
			/* F7: drop the resource listener once BOTH groups were
			 * seen. */
			uint32_t both = ROOM_GROUP_TYPING | ROOM_GROUP_SCREEN;
			if (policy->resource_listener &&
				(policy->usage_reported & both) == both) {
				wl_list_remove(&policy->resource_listener->link);
				free(policy->resource_listener);
				policy->resource_listener = NULL;
			}
		}
		return true; /* Recording gives the contents. */
	}

	/* 3. clipboard is allowed. */
	if (!ok && clipboard_allowed)
		ok = true;

	return ok;
}

bool room_clipboard_read_allowed(struct wl_client *asking,
								 bool is_primary_selection) {
	bool would_refuse = false;
	bool allowed = room_clipboard_rule(asking, is_primary_selection,
									   &would_refuse);
	if (!allowed && would_refuse) {
		/* F6: report a refused read once per client. */
		struct RoomPolicy *policy = room_policy_for_client(asking);
		if (policy && policy->marked &&
			!(policy->usage_reported & ROOM_GROUP_CLIPBOARD)) {
			policy->usage_reported |= ROOM_GROUP_CLIPBOARD;
			room_watch_emit(policy->app ? policy->app : "",
					policy->instance ? policy->instance : "",
					"clipboard", true);
		}
	}
	return allowed;
}

/* ---------- Usage reporting (Recording only) ---------- */

void room_note_resource_created(struct wl_client *client, const char *interface) {
	struct RoomPolicy *policy = room_policy_for_client(client);
	if (!policy || !policy->marked || !policy->recording)
		return;

	for (size_t i = 0;
		 i < sizeof(room_usage_resources) / sizeof(room_usage_resources[0]);
		 i++) {
		if (strcmp(room_usage_resources[i].interface, interface) == 0) {
			enum room_group g = room_usage_resources[i].group;
			/* F6: each group once per client. */
			if (policy->usage_reported & g)
				return;
			policy->usage_reported |= g;
			const char *used =
				g == ROOM_GROUP_TYPING ? "typing" : "screen";
			room_watch_emit(policy->app ? policy->app : "",
					policy->instance ? policy->instance : "", used,
					false);
			/* F7: drop the resource listener once BOTH groups were
			 * seen. */
			uint32_t both = ROOM_GROUP_TYPING | ROOM_GROUP_SCREEN;
			if (policy->resource_listener &&
				(policy->usage_reported & both) == both) {
				wl_list_remove(&policy->resource_listener->link);
				free(policy->resource_listener);
				policy->resource_listener = NULL;
			}
			return;
		}
	}
}

/* ---------- IPC watch ---------- */

/* F10: use ipc.c's ipc_watch_clients list, as the other watches do. The
 * subscribe function just sends {"rooms":true}; ipc.c registers the fd. */
void room_watch_subscribe(int fd) {
	/* On subscribing it sends {"rooms":true} at once, so gimbal-room knows
	 * the watch is running before it starts the app. */
	const char *msg = "{\"rooms\":true}\n";
	send(fd, msg, strlen(msg), 0);
}

void room_watch_emit(const char *app, const char *instance, const char *used,
					 bool blocked) {
	cJSON *json = cJSON_CreateObject();
	cJSON_AddStringToObject(json, "app", app);
	cJSON_AddStringToObject(json, "instance", instance);
	cJSON_AddStringToObject(json, "used", used);
	cJSON_AddBoolToObject(json, "blocked", blocked);
	char *str = cJSON_PrintUnformatted(json);
	cJSON_Delete(json);
	if (!str)
		return;

	size_t len = strlen(str);
	char *msg = malloc(len + 2);
	if (msg) {
		snprintf(msg, len + 2, "%s\n", str);
		/* F10: iterate ipc.c's watch list. We can't reach it directly
		 * (it's static), so ipc.c exposes a helper. */
		ipc_notify_rooms_broadcast(msg, len + 1);
		free(msg);
	}
	free(str);
}

/* Remove the seat focus_change listener (F3). wlroots asserts the
 * listener lists are empty at seat destroy, so this must be called from
 * cleanup() before wl_display_destroy(). */
void room_cleanup(void) {
	if (room_focus_listener_added && server.seat) {
		wl_list_remove(&room_focus_listener.link);
		room_focus_listener_added = false;
	}
}
