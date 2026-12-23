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

	/* Set once both usage groups were seen (Recording only). */
	bool usage_reported;

	/* Engine and app words, for the IPC watch. Owned. */
	char *engine;
	char *app;
	char *instance;
};

/* Create the security context manager and keep it in server. Called from
 * setup() in main.c beside the other globals. (Done directly with
 * wlr_security_context_manager_v1_create; no wrapper needed.) */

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

/* True when the client may read the clipboard right now, per the rule in
 * the brief: its own window in front (or within the last second), it put
 * the contents there itself, or clipboard is allowed / the room is in
 * Recording. Copying is never refused. */
bool room_clipboard_read_allowed(struct wl_client *asking,
								 bool is_primary_selection);

/* Note who copied, for the "it put them there itself" rule. Called from the
 * set_selection handlers in the custom data control and from the ordinary
 * request_set_selection / request_set_primary_selection handlers. */
void room_note_copy(struct wl_client *client, bool is_primary_selection);

/* Record that a Recording client made a resource that counts as use of a
 * group. Called from the resource-created listener. Sends the IPC watch
 * line once per group per client. */
void room_note_resource_created(struct wl_client *client, const char *interface);

/* Send the initial {"rooms":true} and any queued lines to a new watcher.
 * Called from handle_watch_command when the command is "watch rooms". */
void room_watch_subscribe(int fd);

/* Remove a watcher fd when it disconnects. Called from
 * ipc_remove_watch_client. */
void room_watch_unsubscribe(int fd);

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

#endif
