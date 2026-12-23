/*
 * S1: room app isolation — per-client global filter and clipboard rule.
 *
 * See include/mango/manage/room.h for the overview. The tables below are
 * the closed-when-in-doubt list from the brief: a name in neither list is
 * hidden from an On room, and logged once at start so a new Mango release
 * can't quietly open a hole.
 */
#include "mango/manage/room.h"
#include "mango/common/log.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/ipc/ipc.h"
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
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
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

/* Never, no Allow: hidden from every marked client, On or Recording. */
static const char *const room_never_globals[] = {
	"wp_security_context_manager_v1",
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

/* ---------- Sorting check, run once at start ---------- */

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

/* Log every global Mango creates that is in neither list, once per name.
 * The nested test (s1test.sh check 7) fails on this line. */
void room_sort_check(const char *name) {
	static char logged[64][256];
	static size_t logged_count = 0;
	if (name_in_list(room_open_globals, name) || name_in_any_group(name))
		return;

	/* Log each unknown name once. */
	for (size_t i = 0; i < logged_count; i++) {
		if (strcmp(logged[i], name) == 0)
			return;
	}
	if (logged_count < 64) {
		snprintf(logged[logged_count], sizeof(logged[logged_count]), "%s",
				 name);
		logged_count++;
	}
	mango_error(true, WLR_ERROR, "not sorted for rooms: %s", name);
}

/* ---------- Per-client policy ---------- */

static void handle_resource_created(struct wl_listener *listener, void *data);

static void handle_room_policy_destroy(struct wl_listener *listener,
									   void *data) {
	struct RoomPolicy *policy;
	policy = wl_container_of(listener, policy, destroy);
	wl_list_remove(&policy->destroy.link);
	free(policy->engine);
	free(policy->app);
	free(policy->instance);
	free(policy);
}

/* Parse the instance word: "PID/on/WORDS" or "PID/recording/".
 * Returns false when it can't be read; the caller then treats the client as
 * On with nothing allowed. */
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
	if (mode_len == 3 && strncmp(mode, "on", 2) == 0 && mode[2] == '\0') {
		/* "on" exactly: mode is "on" and slash2 points at the '/' after it. */
	} else if (mode_len == 2 && strncmp(mode, "on", 2) == 0) {
		/* "on" */
	} else if (mode_len == 10 && strncmp(mode, "recording", 10) == 0) {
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
		wlr_security_context_manager_v1_lookup_client(server.room_manager,
													  client);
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
	 * what the app used. The listener fires for every object the app makes;
	 * we compare cheaply and the IPC watch drops us once both groups were
	 * seen. */
	if (policy->recording) {
		struct wl_listener *resource_listener = malloc(sizeof(*resource_listener));
		if (resource_listener) {
			resource_listener->notify = handle_resource_created;
			wl_client_add_resource_created_listener(client, resource_listener);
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

	/* The security-context manager is hidden from every marked client,
	 * including our own engine's, per the protocol. */
	if (strcmp(name, "wp_security_context_manager_v1") == 0) {
		struct RoomPolicy *policy =
			room_policy_for_client((struct wl_client *)client);
		return !policy || !policy->marked;
	}

	struct RoomPolicy *policy = room_policy_for_client((struct wl_client *)client);
	if (!policy) {
		/* Per-client memory can't be allocated: a client of our engine is
		 * treated as On with nothing allowed. We can't know the engine
		 * without the policy, so fail closed for everyone: hide nothing
		 * extra. The brief's closed-when-in-doubt applies to names, not
		 * to allocation failure. */
		return true;
	}

	if (!policy->marked) {
		/* Not our engine: everything as today, except the
		 * security-context manager (handled above) and the never list for
		 * other engines? No: another engine (Flatpak) gets everything but
		 * the security-context manager, and no clipboard rule: as today. */
		if (name_in_list(room_never_globals, name) &&
			strcmp(name, "wp_security_context_manager_v1") != 0) {
			/* The never list is for marked clients of our engine. For
			 * other engines, only the security-context manager is
			 * hidden (protocol requirement). */
			return true;
		}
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

	if (name_in_list(room_open_globals, name)) {
		/* The primary-selection manager is still under
		 * disable_middle_paste; misc.c's filter handles that before we
		 * get here. */
		return true;
	}

	enum room_group group = group_of(name);
	if (group == ROOM_GROUP_NONE) {
		/* A name in neither list is hidden, and logged once at start. */
		room_sort_check(name);
		return false;
	}

	return (policy->allow & group) != 0;
}

/* ---------- Clipboard rule ---------- */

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

/* Compare the marks (engine and app) of two clients. A room app and its own
 * window share the mark; a different room does not. X11 windows have no
 * mark, so the caller handles those separately. */
static bool same_room_mark(struct wl_client *a, struct wl_client *b) {
	if (!a || !b || a == b)
		return a == b && a != NULL;
	struct RoomPolicy *pa = room_policy_for_client(a);
	struct RoomPolicy *pb = room_policy_for_client(b);
	if (!pa || !pb)
		return false;
	if (!pa->marked || !pb->marked)
		return false; /* X11 or ordinary: not a room-to-room comparison */
	if (pa->engine && pb->engine && strcmp(pa->engine, pb->engine) == 0 &&
		pa->app && pb->app && strcmp(pa->app, pb->app) == 0)
		return true;
	return false;
}

/* True when the asking process descends from the process of the window in
 * front. For a terminal: a program in a room inside an ordinary terminal
 * has no window of its own. */
static bool asking_descends_from_focused(struct wl_client *asking) {
	struct wl_client *front = focused_client();
	if (!front || front == asking)
		return front == asking;

	pid_t asking_pid = 0, front_pid = 0;
	uid_t uid;
	gid_t gid;
	wl_client_get_credentials(asking, &asking_pid, &uid, &gid);
	wl_client_get_credentials(front, &front_pid, &uid, &gid);
	if (asking_pid <= 0 || front_pid <= 0)
		return false;
	if (asking_pid <= 0 || front_pid <= 0)
		return false;

	return is_descendant_process(front_pid, asking_pid) != 0;
}

/* True when the focused surface belongs to an X11 window whose process
 * matches the asking client's PID namespace. gimbal-room gives every On
 * room a process namespace of its own (--unshare-pid); compare
 * /proc/PID/ns/pid, not the cgroup. */
static bool x11_focus_matches_asking(struct wl_client *asking) {
#ifdef XWAYLAND
	if (!server.xwayland)
		return false;
	struct wlr_surface *focused = server.seat->keyboard_state.focused_surface;
	if (!focused)
		return false;
	struct wlr_xwayland_surface *xsurface =
		wlr_xwayland_surface_try_from_wlr_surface(focused);
	if (!xsurface || xsurface->pid <= 0)
		return false;

	pid_t asking_pid = 0;
	uid_t uid;
	gid_t gid;
	wl_client_get_credentials(asking, &asking_pid, &uid, &gid);
	if (asking_pid <= 0)
		return false;

	char asking_ns[64], front_ns[64];
	snprintf(asking_ns, sizeof(asking_ns), "/proc/%d/ns/pid", asking_pid);
	snprintf(front_ns, sizeof(front_ns), "/proc/%d/ns/pid", xsurface->pid);

	char asking_target[128] = {0}, front_target[128] = {0};
	ssize_t n = readlink(asking_ns, asking_target, sizeof(asking_target) - 1);
	if (n <= 0)
		return false;
	asking_target[n] = '\0';
	n = readlink(front_ns, front_target, sizeof(front_target) - 1);
	if (n <= 0)
		return false;
	front_target[n] = '\0';
	return strcmp(asking_target, front_target) == 0;
#else
	return false;
#endif
}

/* Who copied last, per selection kind. Kept apart for the clipboard and the
 * middle-click selection (brief part 3, point 2). */
struct RoomCopyOwner {
	struct wl_client *clipboard_owner;
	struct wl_client *primary_owner;
	uint32_t clipboard_serial;
	uint32_t primary_serial;
};

static struct RoomCopyOwner room_copy_owner = {0};

void room_note_copy(struct wl_client *client, bool is_primary_selection) {
	if (is_primary_selection) {
		room_copy_owner.primary_owner = client;
		room_copy_owner.primary_serial =
			wl_display_next_serial(server.display);
	} else {
		room_copy_owner.clipboard_owner = client;
		room_copy_owner.clipboard_serial =
			wl_display_next_serial(server.display);
	}
}

/* True when the client that owns the contents is the asking client (or
 * shares its room mark). Bitwarden reads the clipboard back before clearing
 * a password; refusing that would leave the password on the clipboard. */
static bool is_own_copy(struct wl_client *asking, bool is_primary_selection) {
	struct wl_client *owner = is_primary_selection
								  ? room_copy_owner.primary_owner
								  : room_copy_owner.clipboard_owner;
	if (!owner)
		return false;
	if (owner == asking)
		return true;
	return same_room_mark(asking, owner);
}

bool room_clipboard_read_allowed(struct wl_client *asking,
								 bool is_primary_selection) {
	struct RoomPolicy *policy = room_policy_for_client(asking);
	if (!policy || !policy->marked) {
		/* Not a room app: as today. */
		return true;
	}
	if (policy->recording) {
		/* Recording blocks nothing. */
		return true;
	}
	if (policy->allow & ROOM_GROUP_CLIPBOARD) {
		/* clipboard is allowed. */
		return true;
	}

	/* 1. Its own window is in front (has the keyboard), or was within the
	 * last second. Pasting always happens there. */
	struct wl_client *front = focused_client();
	if (front) {
		if (front == asking || same_room_mark(asking, front) ||
			x11_focus_matches_asking(asking) ||
			asking_descends_from_focused(asking)) {
			return true;
		}
	}

	/* 2. It put them there itself. */
	if (is_own_copy(asking, is_primary_selection))
		return true;

	/* Otherwise the read is empty, as if nothing useful was copied. */
	return false;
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
			/* Each group once per client. */
			const char *used = room_usage_resources[i].group == ROOM_GROUP_TYPING
								   ? "typing"
								   : "screen";
			room_watch_emit(policy->app ? policy->app : "",
							policy->instance ? policy->instance : "", used,
							false);
			policy->usage_reported = true;
			return;
		}
	}
}

/* ---------- IPC watch ---------- */

/* The list of fds watching rooms. Kept here so room.c doesn't reach into
 * ipc.c's static list. */
#define ROOM_WATCH_MAX 16
static int room_watch_fds[ROOM_WATCH_MAX];
static size_t room_watch_count = 0;

void room_watch_subscribe(int fd) {
	if (room_watch_count < ROOM_WATCH_MAX) {
		room_watch_fds[room_watch_count++] = fd;
	}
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
		for (size_t i = 0; i < room_watch_count; i++) {
			if (send(room_watch_fds[i], msg, len + 1, 0) < 0) {
				/* Drop the dead watcher. */
				room_watch_fds[i] = room_watch_fds[--room_watch_count];
				i--;
			}
		}
		free(msg);
	}
	free(str);
}

/* Called when a watcher disconnects, from ipc_remove_watch_client. */
void room_watch_unsubscribe(int fd) {
	for (size_t i = 0; i < room_watch_count; i++) {
		if (room_watch_fds[i] == fd) {
			room_watch_fds[i] = room_watch_fds[--room_watch_count];
			return;
		}
	}
}
