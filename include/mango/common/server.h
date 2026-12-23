#ifndef __MANGO_SERVER_H__
#define __MANGO_SERVER_H__ 1

#include "mango/common/types.h"
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <wlr/util/box.h>

/* Tag masks */
#define TAG0_MASK (1U << 31)
#define TAGMASK (server.tagmask)

/* Scene layer ids; the scene tree keeps one tree per layer. */
enum {
	LyrBg,
	LyrBlur,
	LyrBottom,
	LyrTile,
	LyrMaximize,
	LyrFloat,
	LyrTop,
	LyrFullscreen,
	LyrOverlay,
	LyrSpecialDim,
	LyrSpecialTile,
	LyrSpecialMaximize,
	LyrSpecialTop,
	LyrSpecialFloat,
	LyrSpecialFullscreen,
	LyrFadeOut,
	LyrSpecialOverlay,
	LyrIMPopup,
	LyrBlock,
	NUM_LAYERS
};

typedef struct KeyMode {
	char mode[28];
	bool isdefault;
} KeyMode;

struct MangoServer {
	/* Display server / rendering core */
	struct wl_display *display;
	struct wl_event_loop *event_loop;
	struct wlr_backend *backend;
	struct wlr_backend *headless_backend;
	const char *pending_headless_output_name;
	struct wlr_scene *scene;
	struct wlr_scene_tree *layers[NUM_LAYERS];
	struct wlr_scene_tree *layers_wrap[NUM_LAYERS];
	struct wlr_renderer *renderer;
	struct wlr_allocator *allocator;
	struct wlr_compositor *compositor;

	/* wlroots globals */
	struct wlr_xdg_shell *xdg_shell;
	struct wlr_xdg_decoration_manager_v1 *decoration_manager;
	struct wl_list clients;		/* tiling order */
	struct wl_list focus_stack; /* focus order */
	struct wl_list fadeout_clients;
	struct wl_list fadeout_layers;
	struct wlr_idle_notifier_v1 *idle_notifier;
	struct wlr_idle_inhibit_manager_v1 *idle_inhibit_manager;
	struct wlr_layer_shell_v1 *layer_shell;
	struct wlr_output_manager_v1 *output_manager;
	struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_manager;
	struct wlr_keyboard_shortcuts_inhibit_manager_v1
		*keyboard_shortcuts_inhibit;
	struct wlr_virtual_pointer_manager_v1 *virtual_pointer_manager;
	struct wlr_output_power_manager_v1 *power_manager;
	struct wlr_ext_image_copy_capture_manager_v1
		*ext_image_copy_capture_manager;
	struct wlr_pointer_gestures_v1 *pointer_gestures;
	struct wlr_drm_lease_v1_manager *drm_lease_manager;
	struct mango_print_status_manager *print_status_manager;

	/* S1: room app isolation. */
	struct wlr_security_context_manager_v1 *room_manager;

	/* Pointer / cursor */
	struct wlr_cursor *cursor;
	struct wlr_xcursor_manager *cursor_manager;
	struct wlr_session *session;

	/* Session lock */
	struct wlr_scene_rect *root_bg;
	struct wlr_session_lock_manager_v1 *session_lock_manager;
	struct wlr_scene_rect *locked_bg;
	struct wlr_session_lock_v1 *current_lock;
	struct wlr_scene_tree *drag_icon;
	struct wlr_cursor_shape_manager_v1 *cursor_shape_manager;
	struct wlr_pointer_constraints_v1 *pointer_constraints;
	struct wlr_relative_pointer_manager_v1 *relative_pointer_manager;
	struct wlr_pointer_constraint_v1 *active_constraint;

	/* External protocol managers */
	struct wlr_foreign_toplevel_manager_v1 *foreign_toplevel_manager;
	struct wlr_tearing_control_manager_v1 *tearing_control;
	struct wl_listener tearing_new_object_listener;
	struct wlr_input_method_manager_v2 *input_method_manager;
	struct wlr_text_input_manager_v3 *text_input_manager;
	struct mango_input_method_relay *input_method_relay;
	struct wlr_ext_workspace_manager_v1 *ext_workspace_manager;
	struct wl_listener ext_workspace_commit_listener;

	/* Keyboard / seat */
	struct wlr_seat *seat;
	KeyboardGroup *keyboard_group;
	struct wlr_keyboard *last_active_keyboard; /* last keyboard to emit a key;
												  used to query layout */
	struct wl_list input_devices;
	struct wl_list seat_devices;
	struct wl_list standalone_keyboards; /* standalone keyboards list */
	struct wl_list virtual_keyboards;	 /* virtual keyboard list */
	struct wl_list keyboard_shortcut_inhibitors;
	uint32_t cursor_mode;

	/* Touch / tablet */
	struct wlr_tablet_manager_v2 *tablet_manager;
	struct wl_list tablets;
	struct wl_list tablet_pads;
	struct wl_listener tablet_tool_axis_listener;
	struct wl_listener tablet_tool_button_listener;
	struct wl_listener tablet_tool_proximity_listener;
	struct wl_listener tablet_tool_tip_listener;
	struct wl_list touch_points;
	struct wl_listener cursor_touch_down_listener;
	struct wl_listener cursor_touch_up_listener;
	struct wl_listener cursor_touch_cancel_listener;
	struct wl_listener cursor_touch_motion_listener;
	struct wl_listener cursor_touch_frame_listener;

	/* Drag / resize */
	Client *grab_client, *drop_client;
	uint32_t grab_button; /* pointer button that started the grab */
	uint32_t resize_edge;
	uint32_t hover_resize_edge;
	bool hover_resize_floating;
	bool grab_is_border_resize;			   /* grab started by a border click */
	bool grab_was_maximized;			   /* grab started on a maximized window */
	struct wlr_box grab_float_geom;		   /* float_geom saved for a maximized grab */
	struct wlr_box grab_tile_geom;		   /* tiled geometry saved for a tiled drag */
	int32_t grab_iscustomsize;			   /* iscustomsize saved for a maximized grab */
	int32_t grab_trad_split;			   /* traditional split line being dragged */
	int32_t grab_trad_unsnap_zone;		   /* zone of a grabbed snapped window */
	bool grab_trad_origin;				   /* grab started snapped or traditional-floated */
	/* Gimbal (O3): the workspace overview was opened during this move grab. */
	bool grab_wsov_handin;
	/* Gimbal (O4a): a bar named this tag (on that monitor) as where the
	 * window being moved goes when released over the bar; 0 = none. */
	uint32_t drag_target_tag;
	Monitor *drag_target_mon;
	/* Gimbal (O4a): the pointer is over a bar (TOP/OVERLAY layer surface)
	 * during a window move, and the moved window as it was when the move
	 * began, so a release over the bar can put it back. */
	bool drag_over_bar;
	struct {
		bool valid;
		uint32_t tags;
		struct wlr_box geom;
		struct wlr_box float_geom;
		struct wlr_box trad_float_geom;
		int32_t isfloating;
		int32_t ismaximizescreen;
		int32_t isfullscreen;
		int32_t iscustomsize;
		int32_t trad_zone;
		bool trad_floated;
	} grab_restore;
	float grab_trad_old_ratio;			   /* split ratio when the drag began */
	int32_t grab_offset_x, grab_offset_y;  /* client-relative */
	double grab_pointer_x, grab_pointer_y; /* pointer at grab start */
	int32_t drag_begin_cursor_x, drag_begin_cursor_y; /* client-relative */
	bool start_drag_window;

	/* Focus hold (local F1): after a deliberate focus change (a new window,
	 * an activation, a keyboard switch that leaves the pointer where it is)
	 * the client the pointer was over then can't take focus by pointer
	 * motion alone. Ends when the pointer is over anything else, on any other
	 * focus change, on a button press, or when either client goes away. */
	bool focus_hold_active;
	bool focus_hold_under_known;
	Client *focus_hold;
	Client *focus_hold_under;

	bool group_bar_drag_pending;
	Client *group_bar_drag_client;
	double group_bar_drag_x, group_bar_drag_y;
	/* True while the pending bar drag is a right-button drag that keeps the
	 * group together. */
	bool group_bar_drag_whole_group;
	/* A right-press on a title bar opens the window menu on release, unless
	 * the pointer moved far enough to start a move. */
	bool group_bar_menu_pending;
	Client *group_bar_menu_client;
	double group_bar_menu_x, group_bar_menu_y;
	MangoBarDecoration *group_bar_hover;
	int32_t group_bar_hover_button;
	MangoBarDecoration *group_bar_pressed_bar;
	int32_t group_bar_pressed_button;
	MangoBarDecoration *group_bar_last_click_bar;
	uint32_t group_bar_last_click_ms;
	double group_bar_last_click_x, group_bar_last_click_y;
	bool group_bar_double_click_suppress;
	/* Title bar autohide and slide timers, shared by every bar: each fires
	 * at the nearest deadline among them and holds no client. */
	struct wl_event_source *group_bar_hide_timer;
	struct wl_event_source *group_bar_reveal_timer;
	bool drop_to_group;
	/* Hover-to-group: the window under the dragged one, the dwell
	 * deadline, and the one-shot timer that arms the drop. */
	Client *group_drop_candidate;
	uint32_t group_drop_at;
	struct wl_event_source *group_drop_timer;
	bool group_drop_armed;
	/* The running move grab is a right-drag of a whole group: do not join
	 * it into a window it dwells over. */
	bool grab_group_whole;
	/* A maximized grab waits for the first motion past 5 px before it
	 * un-maximizes. */
	bool grab_unmaximize_pending;
	bool grab_was_floating;

	/* Outputs / monitors */
	struct wlr_output_layout *output_layout;
	struct wlr_box scene_geometry;
	struct wl_list monitors;
	Monitor *selected_monitor;
	struct wlr_scene_output_layout *scene_layout;

	/* Layout / gestures */
	int32_t enable_gaps; /* enables gaps; used by toggle_gaps */
	int32_t axis_apply_time;
	int32_t axis_apply_dir;
	int32_t scroller_focus_lock;

	struct Monitor *gesture_drive_mon;
	bool gesture_drive_active;

	uint32_t swipe_fingers;
	double swipe_dx;
	double swipe_dy;

	bool render_border;

	/* Other runtime state */
	uint32_t chvt_backup_tag;
	bool allow_frame_scheduling;
	char chvt_backup_monitor_name[32];
	bool cursor_hidden;
	bool tag_combo;
	char cli_config_path[1024];
	int active_capture_count;
	bool cli_debug_log;
	uint32_t last_hold_keycode;
	uint32_t tagmask; /* default 9 tags; updated with config.tag_num */
	uint32_t next_client_id;

	/* Session lock state */
	int32_t session_locked;
	uint32_t locked_modifiers;
	void *exclusive_focus;
	pid_t child_pid;

	/* Cursor hiding / input keep-alive */
	struct wl_event_source *hide_cursor_source;
	struct wl_event_source *keep_idle_inhibit_source;

	/* Key mode / IPC print-status signal */
	KeyMode key_mode;
	struct wl_signal print_status_signal;

	/* wlroots event listeners */
	struct wl_listener print_status_listener;
	struct wl_listener cursor_axis_listener;
	struct wl_listener cursor_button_listener;
	struct wl_listener cursor_frame_listener;
	struct wl_listener cursor_motion_listener;
	struct wl_listener cursor_motion_absolute_listener;
	struct wl_listener gpu_reset_listener;
	struct wl_event_source *recreate_renderer_source;
	struct wl_listener layout_change_listener;
	struct wl_listener new_idle_inhibitor_listener;
	struct wl_listener new_input_device_listener;
	struct wl_listener new_virtual_keyboard_listener;
	struct wl_listener new_virtual_pointer_listener;
	struct wl_listener new_pointer_constraint_listener;
	struct wl_listener new_output_listener;
	struct wl_listener new_xdg_toplevel_listener;
	struct wl_listener new_xdg_popup_listener;
	struct wl_listener new_xdg_decoration_listener;
	struct wl_listener new_layer_surface_listener;
	struct wl_listener output_manager_apply_listener;
	struct wl_listener output_manager_test_listener;
	struct wl_listener output_power_manager_set_mode_listener;
	struct wl_listener ext_image_copy_capture_manager_new_session_listener;
	struct wl_listener request_cursor_listener;
	struct wl_listener request_set_psel_listener;
	struct wl_listener request_set_sel_listener;
	struct wl_listener request_set_cursor_shape_listener;
	struct wl_listener request_start_drag_listener;
	struct wl_listener start_drag_listener;
	struct wl_listener new_session_lock_listener;
	struct wl_listener drm_lease_request_listener;
	struct wl_listener keyboard_shortcuts_inhibit_new_inhibitor_listener;
	struct wl_listener last_cursor_surface_destroy_listener;

	/* External image capture */
	struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1
		*ext_foreign_toplevel_image_capture_source_manager;
	struct wl_listener new_foreign_toplevel_capture_listener;
	struct wlr_ext_foreign_toplevel_list_v1 *foreign_toplevel_list;

#ifdef XWAYLAND
	struct wlr_xwayland *xwayland;
	struct wl_event_source *sync_keymap;
	struct wl_listener new_xwayland_surface_listener;
	struct wl_listener xwayland_ready_listener;
#endif
};

extern struct MangoServer server;

#endif
