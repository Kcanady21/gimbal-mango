#ifndef __MANAGE_ROOM_H__
#define __MANAGE_ROOM_H__ 1

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_security_context_v1.h>

/* S1: room app isolation.
 *
 * Mango offers every app the same set of Wayland globals. An app placed in
 * an On room by gimbal-room can therefore still type into other windows,
 * photograph the screen, or read the clipboard from behind. The security
 * context protocol marks a client that connects through gimbal-room's
 * private socket; this file decides, per marked client, which globals it
 * sees and when it may read the clipboard.
 *
 * The words gimbal-room sends (both halves must agree):
 *
 *   engine    io.github.kcanady21.gimbal-room
 *   app       the room's id: vibe, flake-pengvin, command-…
 *   instance  PID/on/WORDS or PID/recording/
 *
 * WORDS is what the person allowed, joined with '+', from typing, screen,
 * clipboard. Empty is normal: 4711/on/. A word Mango doesn't know is
 * ignored. An instance it can't read (no mode, or a mode other than on or
 * recording) means On with nothing allowed.
 */

#define ROOM_ENGINE "io.github.kcanady21.gimbal-room"

/* Groups of globals hidden from an On room app that didn't get the word. */
enum room_group {
	ROOM_GROUP_NONE = 0,
	ROOM_GROUP_TYPING = 1 << 0,
	ROOM_GROUP_SCREEN = 1 << 1,
	ROOM_GROUP_CLIPBOARD = 1 << 2, /* clipboard managers stay visible; rule in room.c */
};

/* Per-client room policy, hung on the client's destroy listener. The answer
 * for a client and a global never changes while it's connected (libwayland's
 * rule for global filters), so a changed Allow counts from the app's next
 * start. */
struct RoomPolicy {
	struct wl_listener destroy;

	/* Set when the client is marked by our engine. */
	bool marked;

	/* Mode: on or recording. Unreadable instance means on with nothing. */
	bool recording;

	/* Groups the person allowed in On mode. */
	uint32_t allow;

	/* Groups already reported on the watch, so each is sent once. */
	uint32_t usage_reported;

	/* Resource-created listener, for Recording usage reporting. Owned by
	 * the policy; removed when the client goes or both groups were seen. */
	struct wl_listener *resource_listener;

	/* Engine and app words, for the IPC watch. Owned. */
	char *engine;
	char *app;
	char *instance;
};

/* The global filter. Replaces the body of mango_global_filter(); keeps the
 * primary-selection policy from misc.c. Returns true when the client may
 * see the global. */
bool room_global_filter(const struct wl_client *client,
						const struct wl_global *global, void *data);

/* Look up the policy for a client, creating it on first use. Returns NULL
 * on allocation failure; the caller then treats a client of our engine as
 * On with nothing allowed. */
struct RoomPolicy *room_policy_for_client(struct wl_client *client);

/* True when the client is marked by our engine (gimbal-room). */
bool room_client_is_marked(struct wl_client *client);

/* Look up the security context words for a client, or NULL. Safe to call
 * when the manager is NULL. */
const struct wlr_security_context_v1_state *room_lookup_mark(
	struct wl_client *client);

/* True when the client has any security context mark, whatever the engine
 * (Flatpak included). Used to hide the security-context manager from every
 * marked client. */
bool room_client_has_mark(struct wl_client *client);

/* True when the client may read the clipboard right now, per the rule in
 * the brief: its own window in front (or within the last second), it put
 * the contents there itself, or clipboard is allowed / the room is in
 * Recording. Copying is never refused.
 *
 * For Recording clients this also reports a would-be refusal on the rooms
 * watch (blocked:false) — once per client. */
bool room_clipboard_read_allowed(struct wl_client *asking,
								 bool is_primary_selection);

/* Note who copied through the data control managers, tying the note to the
 * source (not the client): keeps the source, copied engine/app words, and
 * a listener on the source's destroy signal that clears it. A read counts
 * as its own only if that source is still the seat's selection_source (or
 * primary_selection_source). Called from the managers' set_selection
 * handlers after the new source is made. */
void room_copied(struct wl_client *client, void *source,
				 struct wl_signal *destroyed, bool primary);

/* Note an ordinary copy (wl_data_device / zwp_primary_selection), which
 * only names a serial. It was the window in front when that window's
 * client got the serial. Called from the seat's request_set_selection and
 * request_set_primary_selection handlers in misc.c. */
void room_copied_ordinary(void *source, struct wl_signal *destroyed,
						  uint32_t serial, bool primary);

/* Record that a Recording client made a resource that counts as use of a
 * group. Called from the resource-created listener. Sends the IPC watch
 * line once per group per client. */
void room_note_resource_created(struct wl_client *client, const char *interface);

/* Send the initial {"rooms":true} to a new watcher. Called from
 * handle_watch_command when the command is "watch rooms". The watcher is
 * registered in ipc.c's ipc_watch_clients list. */
void room_watch_subscribe(int fd);

/* Push a usage line to all rooms watchers. Called internally. */
void room_watch_emit(const char *app, const char *instance, const char *used,
					 bool blocked);

/* Custom data control managers (copies of wlroots' with the clipboard
 * read rule). Called from setup() in main.c in place of wlroots' two. */
struct wlr_data_control_manager_v1 *room_data_control_manager_v1_create(
	struct wl_display *display);
void room_data_control_device_v1_destroy(
	struct wlr_data_control_device_v1 *device);
struct wlr_ext_data_control_manager_v1 *room_ext_data_control_manager_v1_create(
	struct wl_display *display, uint32_t version);
void room_ext_data_control_device_v1_destroy(
	struct wlr_ext_data_control_device_v1 *device);

/* Remove the seat focus_change listener added for the one-second
 * allowance. Called from cleanup() in main.c before wl_display_destroy(),
 * because wlroots asserts the listener lists are empty. */
void room_cleanup(void);

/* Register the seat focus_change listener for the one-second allowance.
 * Called from setup() in main.c after the seat is created, so the first
 * switch away is never missed. */
void room_seat_setup(void);

#endif
