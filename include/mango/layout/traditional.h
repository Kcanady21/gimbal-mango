#ifndef __LAYOUT_TRADITIONAL_H__
#define __LAYOUT_TRADITIONAL_H__ 1

#include "mango/common/types.h"
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

/* Drop zones of the `traditional` layout, tracked per window (and thus per
 * monitor and tag). TRAD_MAX is never stored on a window: maximizing uses
 * Mango's own ismaximizescreen state, so un-maximize, the window menu's
 * Restore and foreign-toplevel keep working. TRAD_FILL is never stored in
 * trad_zone either: it is the push zone of a maximized window that the fill
 * after a drop (T5) had no room for. It comes back into the largest free
 * piece, or maximized when nothing is snapped, or maximized when restored
 * by hand. */
enum {
	TRAD_NONE = 0,
	TRAD_LEFT,
	TRAD_RIGHT,
	TRAD_TL,
	TRAD_TR,
	TRAD_BL,
	TRAD_BR,
	TRAD_MAX,
	TRAD_FILL,
};

/* Split lines that can be resized by dragging the line between snapped
 * windows. */
enum {
	TRAD_SPLIT_NONE = 0,
	TRAD_SPLIT_COL,
	TRAD_SPLIT_LEFT_ROW,
	TRAD_SPLIT_RIGHT_ROW,
};

void traditional(Monitor *m); /* arrange function */
bool traditional_is_active(Monitor *m);
int32_t traditional_zone_at(Monitor *m, double x, double y);
void traditional_zone_geometry(Monitor *m, uint32_t tag, int32_t zone,
							   struct wlr_box *out);
/* Clamp a floating box onto the monitor. */
void traditional_clamp_to_monitor(Monitor *m, struct wlr_box *box);
/* Called from arrange(): floats windows when the view enters `traditional`,
 * untiles traditionally-floated windows when it leaves, resolves zone
 * conflicts and resets a tag's ratios once its last snapped window is gone. */
void traditional_sync_view(Monitor *m);
void traditional_check_ratios(Monitor *m, uint32_t tag);
/* Grab started on a snapped window: remember it; the window only unsnaps on
 * the first motion, so a plain click leaves it snapped. */
void traditional_drag_begin(Client *c);
/* First motion of such a grab: restore the saved floating size under the
 * pointer at the same relative grab position. */
void traditional_drag_unsnap(Client *c, double x, double y);
bool traditional_drag_unsnap_pending(void);
/* Drop in `traditional`: snap into the zone under the pointer (Kyle's rules),
 * or fall back to the ordinary edge-magnet snap outside any zone. */
void traditional_handle_drop(Client *c);
/* togglefloating / window-menu Float on a snapped window unsnaps it; on an
 * ordinary floating window in `traditional` it does nothing. */
bool traditional_toggle_floating(Client *c);
/* Restoring a minimized window (dock, foreign-toplevel, overview pick): a
 * window pushed out of a zone, or a snapped window minimized by hand, comes
 * back into `zone` on the `traditional` view of `tag` using the same drop
 * rules. TRAD_MAX (and TRAD_FILL, a window the fill had no room for) means it
 * must come back maximized. */
void traditional_after_restore(Client *c, int32_t zone, uint32_t tag);
/* Live drop preview, owned by the monitor. */
void traditional_show_preview(Monitor *m, int32_t zone);
void traditional_hide_preview(Monitor *m);
void traditional_hide_previews(Monitor *keep);
/* Part E: which split line does the inner edge of this snapped window sit
 * on (0 = edge does nothing), and dragging it. */
uint32_t traditional_split_for_edge(Client *c, uint32_t edge);
/* A resize grab on a snapped window's outer edge must do nothing. */
bool traditional_outer_edge_noop(Client *gc, uint32_t edge, double x,
								 double y);
/* Drop the outer edges from a border-resize hit so they show no cursor. */
uint32_t traditional_filter_resize_edges(Client *gc, uint32_t edge);
bool traditional_begin_split_resize(Client *gc, uint32_t edge, double x,
									double y);
void traditional_split_resize(Client *gc);

#endif
