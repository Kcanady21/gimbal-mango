/* The `traditional` layout: every window floats; dragging a window into an
 * edge or corner zone snaps it into a half, a quadrant or maximized, and
 * snapped windows are resized together by dragging the line between them.
 * Local patch (branch local/traditional-layout). */
#include "mango/layout/traditional.h"
#include "mango/animation/client.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/config/parse.h"
#include "mango/layout/arrange.h"
#include "mango/layout/layout.h"
#include "mango/manage/drag_drop.h"
#include "mango/manage/client.h"
#include "mango/manage/monitor.h"
#include "mango/input/pointer.h"
#include <limits.h>
#include <math.h>
#include <scenefx/types/wlr_scene.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <wlr/xcursor.h>

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

bool traditional_is_active(Monitor *m) {
	return m && m->pertag && m->wlr_output && m->wlr_output->enabled &&
		   !m->isoverview &&
		   m->pertag->ltidxs[get_mon_curtag(m)]->id == TRADITIONAL;
}

/* Which zone-slots a window in `zone` blocks on its side of the screen:
 * a half covers both of its quadrants. */
static uint32_t traditional_zone_mask(int32_t zone) {
	switch (zone) {
	case TRAD_LEFT:
		return (1u << TRAD_LEFT) | (1u << TRAD_TL) | (1u << TRAD_BL);
	case TRAD_RIGHT:
		return (1u << TRAD_RIGHT) | (1u << TRAD_TR) | (1u << TRAD_BR);
	case TRAD_TL:
		return 1u << TRAD_TL;
	case TRAD_TR:
		return 1u << TRAD_TR;
	case TRAD_BL:
		return 1u << TRAD_BL;
	case TRAD_BR:
		return 1u << TRAD_BR;
	}
	return 0;
}

/* A window that counts for the drop rules on monitor `m` and tag mask
 * `tag`: on that monitor and tag, not minimized or closing. Global windows
 * are visible on every tag. The rules work on an explicit tag rather than
 * the visible one, so restoring a window onto a hidden tag cannot move or
 * minimize the windows of the tag Kyle is looking at. */
static bool traditional_zone_visible(Client *c, Monitor *m, uint32_t tag) {
	return c && !c->iskilling && !c->isminimized && c->mon == m && tag &&
		   ((c->tags & tag) || c->isglobal);
}

/* A window that holds its zone: snapped and on screen as snapped. A maximized
 * or fullscreen window only remembers the zone it goes back to when restored;
 * it covers the screen, so its zone doesn't count as taken. */
static bool traditional_holds_zone(Client *c) {
	return c->trad_zone != TRAD_NONE && !c->ismaximizescreen &&
		   !c->isfullscreen;
}

/* The window occupying `zone` on this monitor and tag (at most one),
 * ignoring `except` (the window being dropped). */
static Client *traditional_zone_client(Monitor *m, uint32_t tag, int32_t zone,
									   Client *except) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c != except && traditional_zone_visible(c, m, tag) &&
			traditional_holds_zone(c) && c->trad_zone == zone)
			return c;
	}
	return NULL;
}

/* No window blocks `zone` (no occupant of it and no half covering it). */
static bool traditional_zone_free(Monitor *m, uint32_t tag, int32_t zone) {
	uint32_t mask = traditional_zone_mask(zone);
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (!traditional_zone_visible(c, m, tag) || !traditional_holds_zone(c))
			continue;
		if (traditional_zone_mask(c->trad_zone) & mask)
			return false;
	}
	return true;
}

/* No window on this half of the screen (half itself and both quadrants). */
static bool traditional_side_empty(Monitor *m, uint32_t tag, int32_t side) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (!traditional_zone_visible(c, m, tag) || !traditional_holds_zone(c))
			continue;
		if (side == TRAD_LEFT
				? (traditional_zone_mask(c->trad_zone) &
				   ((1u << TRAD_LEFT) | (1u << TRAD_TL) | (1u << TRAD_BL)))
				: (traditional_zone_mask(c->trad_zone) &
				   ((1u << TRAD_RIGHT) | (1u << TRAD_TR) | (1u << TRAD_BR))))
			return false;
	}
	return true;
}

void traditional_clamp_to_monitor(Monitor *m, struct wlr_box *box) {
	if (!m || box->width <= 0 || box->height <= 0)
		return;
	if (box->width > m->m.width)
		box->width = m->m.width;
	if (box->height > m->m.height)
		box->height = m->m.height;
	if (box->x < m->m.x)
		box->x = m->m.x;
	if (box->y < m->m.y)
		box->y = m->m.y;
	if (box->x + box->width > m->m.x + m->m.width)
		box->x = m->m.x + m->m.width - box->width;
	if (box->y + box->height > m->m.y + m->m.height)
		box->y = m->m.y + m->m.height - box->height;
}

/* ------------------------------------------------------------------ */
/* Zones                                                               */
/* ------------------------------------------------------------------ */

/* Zone under a layout-relative point. Hot zones are measured against the
 * whole monitor, so throwing the pointer at the screen edge works even with
 * a bar there; corners are checked before the edge strips. The top edge
 * snaps into the top quadrants at its ends: its outer 25% to TL/TR, the
 * middle 50% to maximize. The bottom edge snaps into the bottom quadrants:
 * its left half to BL, its right half to BR.
 */
int32_t traditional_zone_at(Monitor *m, double x, double y) {
	if (!m || x < m->m.x || y < m->m.y || x >= m->m.x + m->m.width ||
		y >= m->m.y + m->m.height)
		return TRAD_NONE;

	int32_t rx = (int32_t)(x - m->m.x);
	int32_t ry = (int32_t)(y - m->m.y);
	int32_t w = m->m.width, h = m->m.height;
	int32_t corner = MANGO_MIN(config.traditional_corner_size,
							   MANGO_MIN(w, h) / 2);
	int32_t edge = config.traditional_snap_edge;
	bool left_c = rx < corner, right_c = rx >= w - corner;
	bool top_c = ry < corner, bottom_c = ry >= h - corner;

	if (left_c && top_c)
		return TRAD_TL;
	if (right_c && top_c)
		return TRAD_TR;
	if (left_c && bottom_c)
		return TRAD_BL;
	if (right_c && bottom_c)
		return TRAD_BR;

	if (rx < edge)
		return TRAD_LEFT;
	if (rx >= w - edge)
		return TRAD_RIGHT;
	/* Top edge: its outer quarters snap to the top-left/top-right quadrants;
	 * the middle half maximizes. */
	if (ry < edge)
		return rx < w / 4 ? TRAD_TL
						  : (rx >= w - w / 4 ? TRAD_TR : TRAD_MAX);
	/* Bottom edge: its left half snaps to the bottom-left quadrant, its
	 * right half to the bottom-right. */
	if (ry >= h - edge)
		return rx < w / 2 ? TRAD_BL : TRAD_BR;
	return TRAD_NONE;
}

/* Target box of a zone, from the monitor's usable area (which already
 * respects layer-shell exclusive zones such as the bar), the gaps and the
 * tag's split ratios. */
void traditional_zone_geometry(Monitor *m, uint32_t tag, int32_t zone,
							   struct wlr_box *out) {
	int32_t ie = server.enable_gaps;
	int32_t oh = ie ? m->gappoh : 0, ov = ie ? m->gappov : 0;
	int32_t ih = ie ? m->gappih : 0, iv = ie ? m->gappiv : 0;
	float col = m->pertag->trad_col[tag];
	float lrow = m->pertag->trad_left_row[tag];
	float rrow = m->pertag->trad_right_row[tag];

	col = fmaxf(0.1f, fminf(0.9f, col > 0.0f ? col : 0.5f));
	lrow = fmaxf(0.1f, fminf(0.9f, lrow > 0.0f ? lrow : 0.5f));
	rrow = fmaxf(0.1f, fminf(0.9f, rrow > 0.0f ? rrow : 0.5f));

	int32_t uw = m->w.width - 2 * oh;
	int32_t uh = m->w.height - 2 * ov;
	int32_t colw = (int32_t)roundf((uw - ih * ie) * col);
	int32_t lh = (int32_t)roundf((uh - iv * ie) * lrow);
	int32_t rh = (int32_t)roundf((uh - iv * ie) * rrow);
	int32_t rx = m->w.x + oh + colw + ih * ie;

	switch (zone) {
	case TRAD_LEFT:
		*out = (struct wlr_box){.x = m->w.x + oh,
								.y = m->w.y + ov,
								.width = colw,
								.height = uh};
		break;
	case TRAD_RIGHT:
		*out = (struct wlr_box){.x = rx,
								.y = m->w.y + ov,
								.width = uw - colw - ih * ie,
								.height = uh};
		break;
	case TRAD_TL:
		*out = (struct wlr_box){.x = m->w.x + oh,
								.y = m->w.y + ov,
								.width = colw,
								.height = lh};
		break;
	case TRAD_BL:
		*out = (struct wlr_box){.x = m->w.x + oh,
								.y = m->w.y + ov + lh + iv * ie,
								.width = colw,
								.height = uh - lh - iv * ie};
		break;
	case TRAD_TR:
		*out = (struct wlr_box){.x = rx,
								.y = m->w.y + ov,
								.width = uw - colw - ih * ie,
								.height = rh};
		break;
	case TRAD_BR:
		*out = (struct wlr_box){.x = rx,
								.y = m->w.y + ov + rh + iv * ie,
								.width = uw - colw - ih * ie,
								.height = uh - rh - iv * ie};
		break;
	default:
		*out = m->w;
		break;
	}
}

/* ------------------------------------------------------------------ */
/* Snap / unsnap                                                       */
/* ------------------------------------------------------------------ */

/* A window starts floating in `zone`. Its pre-snap floating geometry is
 * remembered so it can go back when it floats again. */
static void trad_forget_covered(Client *c, int32_t zone);

static void traditional_snap_to(Client *c, int32_t zone) {
	if (c->trad_zone == TRAD_NONE &&
		c->float_geom.width > 0 && c->float_geom.height > 0)
		c->trad_float_geom = c->float_geom;
	c->trad_zone = zone;
	/* Callers that squeeze a window set its grow-back target afterwards. */
	c->trad_grow_zone = TRAD_NONE;
	trad_forget_covered(c, zone);
}

/* A maximized or fullscreen window that remembers the space `c` now takes
 * loses that claim: when it is restored it floats at its own size instead of
 * landing on top of `c`. */
static void trad_forget_covered(Client *c, int32_t zone) {
	uint32_t mask = traditional_zone_mask(zone);
	Client *o = NULL;
	wl_list_for_each(o, &server.clients, link) {
		if (o == c || o->mon != c->mon || o->iskilling || o->isminimized ||
			!(o->tags & c->tags) || o->trad_zone == TRAD_NONE ||
			traditional_holds_zone(o))
			continue;
		if (!(traditional_zone_mask(o->trad_zone) & mask))
			continue;
		o->trad_zone = TRAD_NONE;
		if (o->trad_float_geom.width > 0 && o->trad_float_geom.height > 0) {
			struct wlr_box box = o->trad_float_geom;
			traditional_clamp_to_monitor(o->mon, &box);
			o->float_geom = box;
		}
	}
}

/* Back to the saved pre-snap floating geometry, clamped onto the monitor. */
static void traditional_float_window(Client *c) {
	c->trad_zone = TRAD_NONE;
	c->trad_grow_zone = TRAD_NONE;
	struct wlr_box box = c->trad_float_geom;
	if (box.width <= 0 || box.height <= 0)
		box = c->float_geom;
	traditional_clamp_to_monitor(c->mon, &box);
	c->float_geom = box;
	resize(c, box, (ResizeOpts){.interact = 0});
}

/* togglefloating / window-menu unsnap: same as floating, then rearrange so
 * the remaining snapped windows (and the ratio reset) settle. */
void traditional_unsnap(Client *c) {
	traditional_float_window(c);
	traditional_check_ratios(c->mon, get_mon_curtag(c->mon));
	arrange(c->mon, false, false);
}

/* Returns true when `traditional` handles the toggle itself: a snapped
 * window unsnaps (back to its floating geometry) and an ordinary floating
 * window does nothing. Everything else falls through to the normal toggle. */
bool traditional_toggle_floating(Client *c) {
	if (!c || !c->mon || c->mon->isoverview || !traditional_is_active(c->mon))
		return false;
	if (c->trad_zone != TRAD_NONE) {
		traditional_unsnap(c);
		return true;
	}
	if (c->isfloating && !c->ismaximizescreen && !c->isfullscreen)
		return true;
	return false;
}

void traditional_drag_begin(Client *c) {
	if (!c || !c->mon || !c->isfloating || c->ismaximizescreen ||
		c->isfullscreen || c->drag_to_tile)
		return;
	if (!traditional_is_active(c->mon))
		return;
	server.grab_trad_origin =
		(c->trad_zone != TRAD_NONE) || c->trad_floated;
	server.grab_trad_unsnap_zone =
		(c->trad_zone != TRAD_NONE) ? c->trad_zone : 0;
}

bool traditional_drag_unsnap_pending(void) {
	return server.grab_trad_unsnap_zone != 0;
}

/* First motion of a grab that started on a snapped window: restore its
 * saved floating size, keeping the pointer at the same relative grab
 * position (scaled down when the saved size is smaller). */
void traditional_drag_unsnap(Client *c, double x, double y) {
	Monitor *m = c->mon;
	int32_t zone = server.grab_trad_unsnap_zone;
	server.grab_trad_unsnap_zone = 0;
	if (!m || zone == TRAD_NONE)
		return;

	struct wlr_box box = c->trad_float_geom;
	if (box.width <= 0 || box.height <= 0)
		box = c->geom;
	if (box.width > m->w.width)
		box.width = m->w.width;
	if (box.height > m->w.height)
		box.height = m->w.height;

	double fx = 0.5, fy = 0.5;
	if (c->geom.width > 0)
		fx = (double)server.grab_offset_x / c->geom.width;
	if (c->geom.height > 0)
		fy = (double)server.grab_offset_y / c->geom.height;
	fx = fmax(0.0, fmin(1.0, fx));
	fy = fmax(0.0, fmin(1.0, fy));

	c->trad_zone = TRAD_NONE;
	c->trad_grow_zone = TRAD_NONE;
	box.x = (int32_t)round(x) - (int32_t)(fx * box.width);
	box.y = (int32_t)round(y) - (int32_t)(fy * box.height);
	traditional_clamp_to_monitor(m, &box);

	resize(c, box, (ResizeOpts){.interact = 1});
	server.grab_offset_x = (int32_t)(fx * box.width);
	server.grab_offset_y = (int32_t)(fy * box.height);
	/* The drag card was built at the snapped size: rebuild it at the
	 * restored size, under the pointer. */
	if (client_drag_card_active(c)) {
		client_drag_card_cancel(c);
		client_drag_card_begin(c, &box);
	}
}

/* ------------------------------------------------------------------ */
/* Drops (Kyle's rules; the right side mirrors the left)               */
/* ------------------------------------------------------------------ */

static Client *traditional_maximized_client(Monitor *m, uint32_t tag,
											Client *except) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c == except || !traditional_zone_visible(c, m, tag))
			continue;
		if (c->ismaximizescreen)
			return c;
	}
	return NULL;
}

/* An occupant that has nowhere to go is minimized, not floated, with its
 * zone remembered so it can come back when the zone frees. `zone` is
 * TRAD_MAX for the previously maximized window of a maximize drop. */
static void traditional_push_out(Client *c, Monitor *m, uint32_t tag,
								 int32_t zone) {
	static uint32_t next_seq;

	if (!c || c == server.grab_client)
		return;
	c->trad_push_zone = zone;
	c->trad_push_tag = tag;
	c->trad_push_mon = m;
	c->trad_push_seq = ++next_seq;
	c->trad_zone = TRAD_NONE;
	c->trad_grow_zone = TRAD_NONE;
	set_minimized(c);
}

/* Kyle's drop rules, for an explicit zone on monitor `m` and tag `tag`.
 * `c` takes the zone; the right side mirrors the left. Returns true when a
 * window was pushed out. */
static bool traditional_apply_drop(Client *c, int32_t zone, uint32_t tag) {
	Monitor *m = c ? c->mon : NULL;
	if (!m || zone == TRAD_NONE || !tag)
		return false;
	bool pushed = false;

	if (zone == TRAD_MAX) {
		/* Maximize with Mango's own state. Snapped windows underneath keep
		 * their zones; a previous maximized window is pushed out. */
		Client *prev = traditional_maximized_client(m, tag, c);
		/* Un-maximize goes back to the floating box the drop left. A drop
		 * on the top edge leaves that box partly above the screen, so keep
		 * it inside the usable area (below a top bar) first. */
		struct wlr_box *fg = &c->float_geom;
		if (fg->width > 0 && fg->height > 0) {
			fg->width = MANGO_MIN(fg->width, m->w.width);
			fg->height = MANGO_MIN(fg->height, m->w.height);
			fg->x = MANGO_MAX(m->w.x, MANGO_MIN(fg->x, m->w.x + m->w.width -
														  fg->width));
			fg->y = MANGO_MAX(m->w.y, MANGO_MIN(fg->y, m->w.y + m->w.height -
														  fg->height));
		}
		client_set_maximize_screen(c, 1, true);
		if (prev) {
			if (prev->ismaximizescreen)
				client_set_maximize_screen(prev, 0, true);
			traditional_push_out(prev, m, tag, TRAD_MAX);
			pushed = true;
		}
		return pushed;
	}

	bool left_side = (zone == TRAD_LEFT || zone == TRAD_TL || zone == TRAD_BL);

	if (zone == TRAD_LEFT || zone == TRAD_RIGHT) {
		Client *occ = traditional_zone_client(m, tag, zone, c);
		/* Take the zone first: the push below minimizes the occupant, and
		 * the arrange that follows must see the zone taken. */
		traditional_snap_to(c, zone);
		if (occ) {
			/* Rule 1: the occupant moves to the other half when that side
			 * is completely empty; otherwise it is pushed out. */
			int32_t opp = left_side ? TRAD_RIGHT : TRAD_LEFT;
			if (traditional_side_empty(m, tag, opp))
				traditional_snap_to(occ, opp);
			else {
				traditional_push_out(occ, m, tag, occ->trad_zone);
				pushed = true;
			}
		} else {
			/* Rule 2: quadrant windows of this side move to the matching
			 * opposite quadrants when those are free, else they are pushed
			 * out. */
			int32_t q1 = left_side ? TRAD_TL : TRAD_TR;
			int32_t q2 = left_side ? TRAD_BL : TRAD_BR;
			int32_t m1 = left_side ? TRAD_TR : TRAD_TL;
			int32_t m2 = left_side ? TRAD_BR : TRAD_BL;
			Client *w1 = traditional_zone_client(m, tag, q1, c);
			Client *w2 = traditional_zone_client(m, tag, q2, c);
			if (w1) {
				if (traditional_zone_free(m, tag, m1))
					traditional_snap_to(w1, m1);
				else {
					traditional_push_out(w1, m, tag, w1->trad_zone);
					pushed = true;
				}
			}
			if (w2) {
				if (traditional_zone_free(m, tag, m2))
					traditional_snap_to(w2, m2);
				else {
					traditional_push_out(w2, m, tag, w2->trad_zone);
					pushed = true;
				}
			}
		}
	} else {
		Client *occ = traditional_zone_client(m, tag, zone, c);
		traditional_snap_to(c, zone);
		if (occ) {
			/* Rule 4: the occupant moves to the matching opposite quadrant
			 * when that is free; otherwise it is pushed out. */
			int32_t mq = left_side ? (zone == TRAD_TL ? TRAD_TR : TRAD_BR)
								   : (zone == TRAD_TR ? TRAD_TL : TRAD_BL);
			if (traditional_zone_free(m, tag, mq))
				traditional_snap_to(occ, mq);
			else {
				traditional_push_out(occ, m, tag, occ->trad_zone);
				pushed = true;
			}
		} else {
			/* Rule 3: a half window on the same side shrinks into the other
			 * quadrant of that side. */
			int32_t half = left_side ? TRAD_LEFT : TRAD_RIGHT;
			int32_t oq = left_side ? (zone == TRAD_TL ? TRAD_BL : TRAD_TL)
								   : (zone == TRAD_TR ? TRAD_BR : TRAD_TR);
			Client *halfw = traditional_zone_client(m, tag, half, c);
			if (halfw) {
				/* Squeezed: it grows back into the half once this side's
				 * other quadrant frees (or re-maximizes, if it was a
				 * maximized window the fill had shrunk). */
				int32_t grow = halfw->trad_grow_zone == TRAD_MAX ? TRAD_MAX
																 : half;
				traditional_snap_to(halfw, oq);
				halfw->trad_grow_zone = grow;
			}
		}
	}
	return pushed;
}

/* ------------------------------------------------------------------ */
/* Filling the free space after a drop (T5)                            */
/* ------------------------------------------------------------------ */

/* A window that moves into the space a drop left free: visible on this
 * monitor and tag, not the dropped window, not snapped, not fullscreen, not
 * a dialog or other float-type window, not on every tag, not a scratchpad
 * or overlay window, and not marked no_auto_fill. Maximized windows count. */
static bool trad_fill_candidate(Client *f, Client *dropped, Monitor *m,
								uint32_t tag) {
	if (!f || f == dropped || f->mon != m || f->iskilling || f->isminimized)
		return false;
	if (!client_surface(f)->mapped || !(f->tags & tag) || f->isglobal ||
		f->is_in_scratchpad || f->isoverlay)
		return false;
	if (f->isfullscreen)
		return false;
	/* A maximized window may remember the zone it was snapped to before it
	 * was maximized; it still covers the screen, so it fills. */
	if (!f->ismaximizescreen && (f->trad_zone != TRAD_NONE || !f->isfloating))
		return false;
	if (f == server.grab_client || f->drag_to_tile)
		return false;
	if (f->no_auto_fill > 0 || client_is_float_type(f) || client_get_parent(f))
		return false;
	/* Only a group's shown member is in server.clients; guard anyway. */
	if (client_is_group_member(f) && client_group_active(f) != f)
		return false;
	return true;
}

/* The free space as pieces, largest first: a side whose two quadrants are
 * both free is one half piece, a lone free quadrant is a quadrant piece.
 * While there are fewer pieces than `want`, half pieces are split into their
 * quadrants, left side first. Ties: left before right, top before bottom.
 * `split` (may be NULL) reports which sides were split. Returns the count. */
static int32_t trad_fill_pieces(Monitor *m, uint32_t tag, int32_t want,
								int32_t out[4], bool split[2]) {
	bool tl = traditional_zone_free(m, tag, TRAD_TL);
	bool bl = traditional_zone_free(m, tag, TRAD_BL);
	bool tr = traditional_zone_free(m, tag, TRAD_TR);
	bool br = traditional_zone_free(m, tag, TRAD_BR);
	bool half[2] = {tl && bl, tr && br};
	int32_t count = (half[0] ? 1 : (tl + bl)) + (half[1] ? 1 : (tr + br));
	int32_t n = 0;

	if (split)
		split[0] = split[1] = false;
	for (int32_t s = 0; s < 2 && count < want; s++) {
		if (half[s]) {
			half[s] = false;
			count++;
			if (split)
				split[s] = true;
		}
	}

	if (half[0])
		out[n++] = TRAD_LEFT;
	if (half[1])
		out[n++] = TRAD_RIGHT;
	if (!half[0] && tl)
		out[n++] = TRAD_TL;
	if (!half[0] && bl)
		out[n++] = TRAD_BL;
	if (!half[1] && tr)
		out[n++] = TRAD_TR;
	if (!half[1] && br)
		out[n++] = TRAD_BR;
	return n;
}

/* Any window snapped on this monitor and tag. */
static bool trad_view_has_snapped(Monitor *m, uint32_t tag) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (traditional_zone_visible(c, m, tag) && traditional_holds_zone(c))
			return true;
	}
	return false;
}

/* After a user drop of `c` into a half or a quadrant: the other unsnapped
 * windows of the view move into the free space. The maximized one goes
 * first, then the others most recently focused first. A maximized window
 * with no piece left is pushed out (minimized) and comes back when space
 * frees (TRAD_FILL). Returns true when any window moved; `pushed` is set
 * when one was pushed out. */
static bool traditional_fill_free_space(Client *c, Monitor *m, uint32_t tag,
										bool *pushed) {
	Client *f = NULL;
	int32_t cap = 0, n = 0, i;

	wl_list_for_each(f, &server.clients, link) {
		if (trad_fill_candidate(f, c, m, tag))
			cap++;
	}
	if (!cap)
		return false;

	Client **fill = calloc((size_t)cap, sizeof(*fill));
	if (!fill)
		return false;
	/* Maximized first, then the rest in focus-stack order. */
	for (int32_t pass = 0; pass < 2; pass++) {
		wl_list_for_each(f, &server.focus_stack, flink) {
			if (n >= cap)
				break;
			if (!trad_fill_candidate(f, c, m, tag))
				continue;
			if ((pass == 0) != (f->ismaximizescreen != 0))
				continue;
			fill[n++] = f;
		}
	}

	int32_t zones[4];
	bool split[2];
	int32_t p = trad_fill_pieces(m, tag, n, zones, split);
	int32_t take = n < p ? n : p;
	int32_t zone_of[4] = {TRAD_NONE, TRAD_NONE, TRAD_NONE, TRAD_NONE};
	for (i = 0; i < take; i++)
		zone_of[i] = zones[i];

	/* A half split for two fillers: the higher one takes the top quadrant;
	 * a maximized filler counts as the higher one. */
	for (int32_t s = 0; s < 2; s++) {
		int32_t qt = s == 0 ? TRAD_TL : TRAD_TR;
		int32_t qb = s == 0 ? TRAD_BL : TRAD_BR;
		int32_t it = -1, ib = -1;
		if (!split[s])
			continue;
		for (i = 0; i < take; i++) {
			if (zone_of[i] == qt)
				it = i;
			else if (zone_of[i] == qb)
				ib = i;
		}
		if (it < 0 || ib < 0)
			continue;
		Client *a = fill[it], *b = fill[ib];
		bool swap;
		if (!!a->ismaximizescreen != !!b->ismaximizescreen)
			swap = b->ismaximizescreen;
		else
			swap = b->geom.y + b->geom.height / 2 <
				   a->geom.y + a->geom.height / 2;
		if (swap) {
			zone_of[it] = qb;
			zone_of[ib] = qt;
		}
	}

	bool changed = false;
	for (i = 0; i < n; i++) {
		f = fill[i];
		if (i < take) {
			/* Straight from maximized into the zone: un-maximize with
			 * Mango's own state, then the arrange below resizes it into the
			 * zone in the same frame, so the move animates from the
			 * maximized box with no stop at the floating size. The floating
			 * size kept for a later unsnap is the pre-maximize one. */
			bool was_max = f->ismaximizescreen;
			if (was_max)
				client_set_maximize_screen(f, 0, false);
			if (!f->isfloating) {
				f->trad_floated = true;
				client_set_floating(f, 1, false);
			}
			traditional_snap_to(f, zone_of[i]);
			/* Shrunk to make room: it grows back when the space frees. */
			if (was_max)
				f->trad_grow_zone = TRAD_MAX;
			else if (zone_of[i] == TRAD_TL || zone_of[i] == TRAD_BL)
				f->trad_grow_zone = TRAD_LEFT;
			else if (zone_of[i] == TRAD_TR || zone_of[i] == TRAD_BR)
				f->trad_grow_zone = TRAD_RIGHT;
			changed = true;
		} else if (f->ismaximizescreen && p == 0) {
			/* No room: minimize it; it comes back when space frees. */
			client_set_maximize_screen(f, 0, false);
			/* Its size for later: the floating size from before it was
			 * snapped, or from before it was maximized. */
			if (f->trad_zone == TRAD_NONE && f->float_geom.width > 0 &&
				f->float_geom.height > 0)
				f->trad_float_geom = f->float_geom;
			traditional_push_out(f, m, tag, TRAD_FILL);
			*pushed = true;
			changed = true;
		}
		/* Everything else stays where it is. */
	}
	free(fill);
	return changed;
}

void traditional_handle_drop(Client *c) {
	Monitor *m = c ? c->mon : NULL;
	if (!m || c->iskilling || !client_surface(c)->mapped) {
		apply_window_snap(c);
		return;
	}
	int32_t zone = traditional_zone_at(m, server.cursor->x, server.cursor->y);
	/* Placed by hand: it no longer grows back anywhere. */
	c->trad_grow_zone = TRAD_NONE;

	if (zone == TRAD_NONE) {
		/* Outside any zone: the ordinary edge-magnet snap applies. Arrange
		 * anyway: a zone may have just been freed, and the pushed-out
		 * windows are checked in there. */
		apply_window_snap(c);
		traditional_check_ratios(m, get_mon_curtag(m));
		arrange(m, false, false);
		return;
	}

	uint32_t tag = m->tagset[m->seltags] & TAGMASK;
	bool pushed = traditional_apply_drop(c, zone, tag);
	/* This arrange also brings back pushed-out windows whose zone the drop
	 * freed (traditional_restore_pushed), so the fill below only takes what
	 * they left. */
	arrange(m, false, false);
	if (config.traditional_auto_fill && zone != TRAD_MAX &&
		c->trad_zone == zone && !c->isminimized && c->mon == m &&
		traditional_is_active(m)) {
		if (traditional_fill_free_space(c, m, tag, &pushed))
			arrange(m, false, false);
	}
	/* Pushing an occupant out minimizes it, which moves focus; keep it on
	 * the window that was just dropped, as a plain drop does. */
	if (pushed && !c->isminimized && VISIBLEON(c, m))
		client_focus(c, (FocusOpts){.lift = true});
}

/* A minimized window being restored: put it back into `zone` on a
 * `traditional` view using the drop rules, or bring it back maximized. */
void traditional_after_restore(Client *c, int32_t zone, uint32_t tag) {
	Monitor *m = c ? c->mon : NULL;
	uint32_t idx = tag ? get_tags_first_tag_num(tag) : 0;
	bool trad_view = m && idx < PERTAG_SLOTS && tag &&
					 m->pertag->ltidxs[idx]->id == TRADITIONAL;
	if (!m || zone == TRAD_NONE || !trad_view)
		return;
	c->trad_grow_zone = TRAD_NONE;

	/* TRAD_FILL here is a hand restore (the automatic return turns it into
	 * a real zone or TRAD_MAX first): back maximized, as it was. */
	if (zone == TRAD_MAX || zone == TRAD_FILL) {
		Client *prev = traditional_maximized_client(m, tag, c);
		if (prev) {
			if (prev->ismaximizescreen)
				client_set_maximize_screen(prev, 0, true);
			traditional_push_out(prev, m, tag, TRAD_MAX);
		}
		client_set_maximize_screen(c, 1, true);
		return;
	}

	c->trad_zone = zone;
	traditional_apply_drop(c, zone, tag);

	/* Size it even when its tag is not the visible one: `traditional()`
	 * only arranges visible windows. */
	struct wlr_box box;
	traditional_zone_geometry(m, idx, zone, &box);
	resize(c, box, (ResizeOpts){.interact = 0});
}

/* ------------------------------------------------------------------ */
/* Split-line resize (part E)                                          */
/* ------------------------------------------------------------------ */

/* Which split line the grabbed edge of a snapped window sits on; 0 when the
 * edge is against the screen and must do nothing. */
uint32_t traditional_split_for_edge(Client *c, uint32_t edge) {
	switch (c->trad_zone) {
	case TRAD_LEFT:
		return edge == WLR_EDGE_RIGHT ? TRAD_SPLIT_COL : 0;
	case TRAD_RIGHT:
		return edge == WLR_EDGE_LEFT ? TRAD_SPLIT_COL : 0;
	case TRAD_TL:
		if (edge == WLR_EDGE_BOTTOM)
			return TRAD_SPLIT_LEFT_ROW;
		if (edge == WLR_EDGE_RIGHT)
			return TRAD_SPLIT_COL;
		return 0;
	case TRAD_TR:
		if (edge == WLR_EDGE_BOTTOM)
			return TRAD_SPLIT_RIGHT_ROW;
		if (edge == WLR_EDGE_LEFT)
			return TRAD_SPLIT_COL;
		return 0;
	case TRAD_BL:
		if (edge == WLR_EDGE_TOP)
			return TRAD_SPLIT_LEFT_ROW;
		if (edge == WLR_EDGE_RIGHT)
			return TRAD_SPLIT_COL;
		return 0;
	case TRAD_BR:
		if (edge == WLR_EDGE_TOP)
			return TRAD_SPLIT_RIGHT_ROW;
		if (edge == WLR_EDGE_LEFT)
			return TRAD_SPLIT_COL;
		return 0;
	}
	return 0;
}

/* Nearest side of the window to the pointer, restricted to `mask`, for the
 * Super+right-drag path that carries no explicit edge and for corner grabs
 * that name two edges. */
static uint32_t traditional_nearest_edge(Client *c, uint32_t mask, double x,
										 double y) {
	double dl = x - c->geom.x;
	double dr = c->geom.x + c->geom.width - x;
	double dt = y - c->geom.y;
	double db = c->geom.y + c->geom.height - y;
	double mn = 1e18;
	uint32_t best = 0;
	if ((mask & WLR_EDGE_LEFT) && dl < mn) {
		mn = dl;
		best = WLR_EDGE_LEFT;
	}
	if ((mask & WLR_EDGE_RIGHT) && dr < mn) {
		mn = dr;
		best = WLR_EDGE_RIGHT;
	}
	if ((mask & WLR_EDGE_TOP) && dt < mn) {
		mn = dt;
		best = WLR_EDGE_TOP;
	}
	if ((mask & WLR_EDGE_BOTTOM) && db < mn)
		best = WLR_EDGE_BOTTOM;
	return best;
}

/* The split line a resize grab on this window and edge would move; 0 when
 * the edge is an outer one. `edge` 0 means "nearest edge"; a corner grab
 * naming two edges uses whichever is nearer the pointer. */
static uint32_t traditional_split_at(Client *gc, uint32_t edge, double x,
									 double y) {
	if (edge == 0)
		edge = WLR_EDGE_LEFT | WLR_EDGE_RIGHT | WLR_EDGE_TOP |
			   WLR_EDGE_BOTTOM;
	if (edge & (edge - 1))
		edge = traditional_nearest_edge(gc, edge, x, y);
	return traditional_split_for_edge(gc, edge);
}

/* A resize grab that `traditional` owns: a snapped, ordinary floating
 * window of an active `traditional` view. */
static bool traditional_split_applies(Client *gc) {
	return gc && gc->mon && gc->isfloating && !gc->drag_to_tile &&
		   !gc->isfullscreen && !gc->ismaximizescreen &&
		   gc->trad_zone != TRAD_NONE && gc->trad_zone != TRAD_MAX &&
		   traditional_is_active(gc->mon);
}

/* True when this resize grab must do nothing: a snapped window's outer
 * edge, which sits against the screen. */
bool traditional_outer_edge_noop(Client *gc, uint32_t edge, double x,
								 double y) {
	return traditional_split_applies(gc) &&
		   traditional_split_at(gc, edge, x, y) == 0;
}

/* Keep only the edges of a snapped window that sit on a split line, so the
 * border-hover cursor never offers a resize on an outer edge. */
uint32_t traditional_filter_resize_edges(Client *gc, uint32_t edge) {
	uint32_t keep = 0;
	if (!traditional_split_applies(gc))
		return edge;
	if ((edge & WLR_EDGE_LEFT) &&
		traditional_split_for_edge(gc, WLR_EDGE_LEFT))
		keep |= WLR_EDGE_LEFT;
	if ((edge & WLR_EDGE_RIGHT) &&
		traditional_split_for_edge(gc, WLR_EDGE_RIGHT))
		keep |= WLR_EDGE_RIGHT;
	if ((edge & WLR_EDGE_TOP) && traditional_split_for_edge(gc, WLR_EDGE_TOP))
		keep |= WLR_EDGE_TOP;
	if ((edge & WLR_EDGE_BOTTOM) &&
		traditional_split_for_edge(gc, WLR_EDGE_BOTTOM))
		keep |= WLR_EDGE_BOTTOM;
	return keep;
}

bool traditional_begin_split_resize(Client *gc, uint32_t edge, double x,
									double y) {
	if (!traditional_split_applies(gc))
		return false;

	uint32_t split = traditional_split_at(gc, edge, x, y);
	if (!split)
		return false; /* outer edge: does nothing for a snapped window */

	server.grab_trad_split = (int32_t)split;
	server.cursor_mode = CurResize;
	wlr_cursor_set_xcursor(server.cursor, server.cursor_manager,
						   split == TRAD_SPLIT_COL ? "col-resize"
												   : "row-resize");
	server.grab_pointer_x = server.cursor->x;
	server.grab_pointer_y = server.cursor->y;
	return true;
}

/* Drag the split line: every snapped window touching it follows, coalesced
 * once per frame like the other resize paths. */
void traditional_split_resize(Client *gc) {
	Monitor *m = gc ? gc->mon : NULL;
	if (!m || m->isoverview || server.grab_trad_split == TRAD_SPLIT_NONE)
		return;
	if (m->last_resize_frame == m->frame_serial)
		return;
	m->last_resize_frame = m->frame_serial;

	uint32_t tag = get_mon_curtag(m);
	float *ratio = NULL;
	float usable = 1.0f;
	int32_t ie = server.enable_gaps;
	int32_t oh = ie ? m->gappoh : 0, ov = ie ? m->gappov : 0;
	int32_t ih = ie ? m->gappih : 0, iv = ie ? m->gappiv : 0;
	if (server.grab_trad_split == TRAD_SPLIT_COL) {
		ratio = &m->pertag->trad_col[tag];
		/* The ratio applies to the same span the zone geometry uses:
		 * usable width minus the outer gaps and the inner gap. */
		usable = m->w.width - 2 * oh - ih * ie;
	} else if (server.grab_trad_split == TRAD_SPLIT_LEFT_ROW) {
		ratio = &m->pertag->trad_left_row[tag];
		usable = m->w.height - 2 * ov - iv * ie;
	} else if (server.grab_trad_split == TRAD_SPLIT_RIGHT_ROW) {
		ratio = &m->pertag->trad_right_row[tag];
		usable = m->w.height - 2 * ov - iv * ie;
	} else {
		return;
	}
	if (usable <= 0)
		return;

	if (!server.start_drag_window) {
		server.drag_begin_cursor_x = server.cursor->x;
		server.drag_begin_cursor_y = server.cursor->y;
		server.start_drag_window = true;
		server.grab_trad_old_ratio = *ratio;
		return;
	}

	int32_t dx = server.cursor->x - server.drag_begin_cursor_x;
	int32_t dy = server.cursor->y - server.drag_begin_cursor_y;
	float delta = server.grab_trad_split == TRAD_SPLIT_COL
					  ? (float)dx / usable
					  : (float)dy / usable;

	float new_ratio = server.grab_trad_old_ratio + delta;
	/* No zone may get narrower or shorter than 10% of the usable area. */
	new_ratio = fmaxf(0.1f, fminf(0.9f, new_ratio));
	if (new_ratio == *ratio)
		return;
	*ratio = new_ratio;

	arrange(m, false, false);
}

/* ------------------------------------------------------------------ */
/* Ratios                                                              */
/* ------------------------------------------------------------------ */

static bool traditional_has_snapped(Monitor *m, uint32_t tag) {
	Client *c = NULL;
	wl_list_for_each(c, &server.clients, link) {
		if (c->iskilling || c->isminimized || c->mon != m)
			continue;
		if (!(c->tags & m->tagset[m->seltags]))
			continue;
		if (c->trad_zone != TRAD_NONE)
			return true;
	}
	(void)tag;
	return false;
}

/* When the last snapped window of a monitor-and-tag is gone (floated,
 * closed or moved), its ratios go back to 0.5. Skipped while a grab is
 * alive so an unsnap-and-resnap drag keeps the ratios. */
void traditional_check_ratios(Monitor *m, uint32_t tag) {
	if (!m || !m->pertag || server.grab_client)
		return;
	if (traditional_has_snapped(m, tag))
		return;
	m->pertag->trad_col[tag] = 0.5f;
	m->pertag->trad_left_row[tag] = 0.5f;
	m->pertag->trad_right_row[tag] = 0.5f;
}

/* Bring back the pushed-out windows whose zone has freed again, most recent
 * first, on their remembered tag. One central check per arrange. */
static bool traditional_pushed_checking;

static void traditional_restore_pushed(Monitor *m) {
	if (traditional_pushed_checking || !m || !m->pertag)
		return;
	traditional_pushed_checking = true;

	for (;;) {
		Client *best = NULL;
		Client *c = NULL;
		uint32_t now = m->tagset[m->seltags] & TAGMASK;
		wl_list_for_each(c, &server.clients, link) {
			if (!c || c->trad_push_mon != m || c->mon != m)
				continue;
			if (c->trad_push_zone == TRAD_NONE || !c->trad_push_tag)
				continue;
			/* A window restored by another path (dock activation, X11
			 * activate) is no longer minimized; its push state is stale.
			 * Clear it so it is never re-tagged or re-snapped while Kyle
			 * is already using it. */
			if (!c->isminimized || !c->user_minimized) {
				c->trad_push_zone = TRAD_NONE;
				c->trad_push_tag = 0;
				c->trad_push_mon = NULL;
				c->trad_push_seq = 0;
				continue;
			}
			uint32_t idx = get_tags_first_tag_num(c->trad_push_tag);
			if (idx >= PERTAG_SLOTS ||
				m->pertag->ltidxs[idx]->id != TRADITIONAL)
				continue;
			if (c->trad_push_zone == TRAD_MAX) {
				if (traditional_maximized_client(m, c->trad_push_tag, c))
					continue;
			} else if (c->trad_push_zone == TRAD_FILL) {
				/* A maximized window the fill had no room for: back as soon
				 * as any piece is free, unless another window is maximized
				 * on that view now. */
				int32_t z[4];
				if (traditional_maximized_client(m, c->trad_push_tag, c) ||
					trad_fill_pieces(m, c->trad_push_tag, 1, z, NULL) == 0)
					continue;
			} else if (!traditional_zone_free(m, c->trad_push_tag,
											 c->trad_push_zone)) {
				continue;
			}
			if (!best || c->trad_push_seq > best->trad_push_seq)
				best = c;
		}
		if (!best)
			break;
		/* A TRAD_FILL window comes back un-maximized into the largest free
		 * piece, or maximized when nothing is snapped on its view any more. */
		bool regrow = false;
		if (best->trad_push_zone == TRAD_FILL) {
			int32_t z[4];
			best->trad_push_zone =
				trad_view_has_snapped(m, best->trad_push_tag) &&
						trad_fill_pieces(m, best->trad_push_tag, 1, z, NULL) > 0
					? z[0]
					: TRAD_MAX;
			regrow = best->trad_push_zone != TRAD_MAX;
		}
		/* It does not take focus unless nothing else on its view has it. */
		bool focus = (now & best->trad_push_tag) != 0 &&
					 (!m->sel || m->sel->isminimized || !VISIBLEON(m->sel, m));
		restore_user_minimized_on(best, best->trad_push_tag, focus);
		/* It was maximized before the fill had no room for it: once the
		 * others are gone, it maximizes again. */
		if (regrow && best->trad_zone != TRAD_NONE)
			best->trad_grow_zone = TRAD_MAX;
	}

	traditional_pushed_checking = false;
}

/* ------------------------------------------------------------------ */
/* Auto-snap on entering `traditional`                                 */
/* ------------------------------------------------------------------ */

/* One tiled window at the moment of the switch. A group is represented by
 * its shown member; the parked members follow through client_replace(). */
typedef struct TradUnit {
	Client *c;
	struct wlr_box box; /* target frame at the switch, c->geom */
	int64_t area;
	int32_t cx, cy;
	int32_t rank; /* focus-stack order: lower is nearer the top */
	int32_t zone;
	bool maximize;
	bool keep;
	int32_t uf;
} TradUnit;

/* A window that was already floating when the view switched. It keeps its
 * place on top of the auto-snap's windows; `rank` is its focus-stack order
 * (lower is nearer the top), so the array can restore their relative order. */
typedef struct TradPreFloat {
	Client *c;
	int32_t rank;
} TradPreFloat;

typedef struct TradSnap {
	TradUnit *units;
	int32_t count;
	TradPreFloat *prefloats;
	int32_t prefloat_count;
} TradSnap;

/* The windows that make up the view being switched: visible, tiled on this
 * monitor and tag, not minimized/fullscreen/maximized, and not mid-drag. */
static bool trad_unit_candidate(Client *c, Monitor *m) {
	if (!c || c->mon != m || c->iskilling || c->isminimized)
		return false;
	if (!VISIBLEON(c, m))
		return false;
	if (c->isfloating || c->isfullscreen || c->ismaximizescreen)
		return false;
	if (c == server.grab_client || c->drag_to_tile)
		return false;
	/* Only the shown member of a group is in server.clients; guard anyway. */
	if (client_is_group_member(c) && client_group_active(c) != c)
		return false;
	return true;
}

static int64_t trad_box_area(const struct wlr_box *b) {
	if (b->width <= 0 || b->height <= 0)
		return 0;
	return (int64_t)b->width * b->height;
}

static int64_t trad_box_overlap(const struct wlr_box *a,
								const struct wlr_box *b) {
	int64_t x1 = a->x > b->x ? a->x : b->x;
	int64_t y1 = a->y > b->y ? a->y : b->y;
	int64_t x2 = a->x + a->width < b->x + b->width ? a->x + a->width
												  : b->x + b->width;
	int64_t y2 = a->y + a->height < b->y + b->height ? a->y + a->height
													 : b->y + b->height;
	if (x2 <= x1 || y2 <= y1)
		return 0;
	return (x2 - x1) * (y2 - y1);
}

/* Less than half of the tiled area is on the monitor. */
static bool trad_unit_offscreen(Monitor *m, const struct wlr_box *b) {
	int64_t area = trad_box_area(b);
	if (area <= 0)
		return true;
	return trad_box_overlap(b, &m->m) * 2 < area;
}

/* Two units overlap when their boxes overlap by more than a quarter of the
 * smaller one: monocle/deck stack windows on one box. */
static bool trad_units_overlap(const TradUnit *a, const TradUnit *b) {
	int64_t smaller = a->area < b->area ? a->area : b->area;
	if (smaller <= 0)
		return false;
	return trad_box_overlap(&a->box, &b->box) * 4 > smaller;
}

static int32_t trad_uf_find(TradUnit *u, int32_t i) {
	while (u[i].uf != i) {
		u[i].uf = u[u[i].uf].uf;
		i = u[i].uf;
	}
	return i;
}

static void trad_uf_union(TradUnit *u, int32_t a, int32_t b) {
	a = trad_uf_find(u, a);
	b = trad_uf_find(u, b);
	if (a != b)
		u[b].uf = a;
}

static int trad_cmp_area_desc(const void *pa, const void *pb) {
	const TradUnit *a = *(const TradUnit *const *)pa;
	const TradUnit *b = *(const TradUnit *const *)pb;
	if (a->area != b->area)
		return a->area > b->area ? -1 : 1;
	if (a->c->id != b->c->id)
		return a->c->id < b->c->id ? -1 : 1;
	return 0;
}

static int trad_cmp_cy(const void *pa, const void *pb) {
	const TradUnit *a = *(const TradUnit *const *)pa;
	const TradUnit *b = *(const TradUnit *const *)pb;
	if (a->cy != b->cy)
		return a->cy < b->cy ? -1 : 1;
	if (a->c->id != b->c->id)
		return a->c->id < b->c->id ? -1 : 1;
	return 0;
}

/* Snapshot the units before anything is floated: c->geom is the target
 * frame, not the mid-animation box. Off-screen units and all but the
 * topmost window of an overlapping set are dropped from the units (they
 * float with the rest). */
static void trad_snapshot_units(Monitor *m, TradSnap *snap) {
	Client *c = NULL;
	int32_t cap = 0, n = 0, i, j;

	snap->units = NULL;
	snap->count = 0;

	wl_list_for_each(c, &server.clients, link) {
		if (trad_unit_candidate(c, m))
			cap++;
	}
	if (!cap)
		return;

	TradUnit *u = calloc((size_t)cap, sizeof(*u));
	if (!u)
		return;

	wl_list_for_each(c, &server.clients, link) {
		if (!trad_unit_candidate(c, m))
			continue;
		u[n].c = c;
		u[n].box = c->geom;
		u[n].area = trad_box_area(&c->geom);
		u[n].cx = c->geom.x + c->geom.width / 2;
		u[n].cy = c->geom.y + c->geom.height / 2;
		u[n].rank = INT32_MAX;
		u[n].zone = TRAD_NONE;
		u[n].keep = !trad_unit_offscreen(m, &c->geom);
		u[n].uf = n;
		n++;
	}

	/* Focus order is the stacking order: focus lifts raise the window. */
	int32_t rank = 0;
	Client *f = NULL;
	wl_list_for_each(f, &server.focus_stack, flink) {
		for (i = 0; i < n; i++) {
			if (u[i].c == f) {
				u[i].rank = rank;
				break;
			}
		}
		rank++;
	}

	for (i = 0; i < n; i++) {
		if (!u[i].keep)
			continue;
		for (j = i + 1; j < n; j++) {
			if (u[j].keep && trad_units_overlap(&u[i], &u[j]))
				trad_uf_union(u, i, j);
		}
	}

	int32_t *top = calloc((size_t)n, sizeof(*top));
	if (!top) {
		free(u);
		return;
	}
	for (i = 0; i < n; i++)
		top[i] = -1;
	for (i = 0; i < n; i++) {
		if (!u[i].keep)
			continue;
		int32_t root = trad_uf_find(u, i);
		if (top[root] < 0 || u[i].rank < u[top[root]].rank)
			top[root] = i;
	}
	for (i = 0; i < n; i++) {
		if (u[i].keep && top[trad_uf_find(u, i)] != i)
			u[i].keep = false;
	}
	free(top);

	snap->units = u;
	snap->count = n;
}

/* The windows that were already floating before the switch, so the raise
 * after the auto-snap can put them back on top of the windows this pass
 * floated or snapped. Their focus-stack order is recorded before the float
 * pass changes anything. */
static void trad_snapshot_prefloats(Monitor *m, TradSnap *snap) {
	Client *c = NULL, *f = NULL;
	int32_t cap = 0, n = 0, i, rank = 0;

	snap->prefloats = NULL;
	snap->prefloat_count = 0;

	wl_list_for_each(c, &server.clients, link) {
		if (!c || c->mon != m || c->iskilling || c->isminimized ||
			!VISIBLEON(c, m) || !c->isfloating || c->isfullscreen)
			continue;
		cap++;
	}
	if (!cap)
		return;

	TradPreFloat *p = calloc((size_t)cap, sizeof(*p));
	if (!p)
		return;

	wl_list_for_each(c, &server.clients, link) {
		if (!c || c->mon != m || c->iskilling || c->isminimized ||
			!VISIBLEON(c, m) || !c->isfloating || c->isfullscreen)
			continue;
		p[n].c = c;
		p[n].rank = INT32_MAX;
		n++;
	}

	wl_list_for_each(f, &server.focus_stack, flink) {
		for (i = 0; i < n; i++) {
			if (p[i].c == f) {
				p[i].rank = rank;
				break;
			}
		}
		rank++;
	}

	snap->prefloats = p;
	snap->prefloat_count = n;
}

/* Reserve a zone for a unit. A unit whose zone is already taken stays
 * floating; the assignment is visible to the following checks through
 * c->trad_zone. */
static void trad_assign_zone(Monitor *m, uint32_t mask, TradUnit *u,
							 int32_t zone) {
	if (!u || u->zone != TRAD_NONE || zone == TRAD_NONE)
		return;
	if (!traditional_zone_free(m, mask, zone))
		return;
	u->zone = zone;
	u->c->trad_zone = zone;
}

/* Left (or right) side of case B. `list` is in vertical order. */
static void trad_assign_side(Monitor *m, uint32_t mask, TradUnit **list,
							 int32_t n, bool left) {
	if (n <= 0)
		return;

	if (n == 1) {
		trad_assign_zone(m, mask, list[0], left ? TRAD_LEFT : TRAD_RIGHT);
		return;
	}

	if (n == 2) {
		trad_assign_zone(m, mask, list[0], left ? TRAD_TL : TRAD_TR);
		trad_assign_zone(m, mask, list[1], left ? TRAD_BL : TRAD_BR);
		return;
	}

	/* 3 or more: the two largest take the quadrants by vertical order. */
	TradUnit *best[2] = {NULL, NULL};
	for (int32_t i = 0; i < n; i++) {
		if (!best[0] || list[i]->area > best[0]->area) {
			best[1] = best[0];
			best[0] = list[i];
		} else if (!best[1] || list[i]->area > best[1]->area) {
			best[1] = list[i];
		}
	}
	if (!best[0] || !best[1])
		return;
	TradUnit *top = best[0]->cy <= best[1]->cy ? best[0] : best[1];
	TradUnit *bottom = top == best[0] ? best[1] : best[0];
	trad_assign_zone(m, mask, top, left ? TRAD_TL : TRAD_TR);
	trad_assign_zone(m, mask, bottom, left ? TRAD_BL : TRAD_BR);
}

/* Cases A, B and C, measured on the snapshot boxes. */
static void trad_classify(Monitor *m, uint32_t tag, uint32_t mask,
						  TradSnap *snap) {
	TradUnit **kept = NULL;
	int32_t n = 0, i;

	if (!snap || !snap->units || snap->count <= 0)
		return;

	kept = calloc((size_t)snap->count, sizeof(*kept));
	if (!kept)
		return;
	for (i = 0; i < snap->count; i++)
		if (snap->units[i].keep)
			kept[n++] = &snap->units[i];
	if (!n) {
		free(kept);
		return;
	}

	if (n == 1) {
		/* Case A: maximize, unless one is already maximized here. */
		if (!traditional_maximized_client(m, mask, kept[0]->c))
			kept[0]->maximize = true;
		free(kept);
		return;
	}

	bool full_width = false;
	for (i = 0; i < n; i++) {
		if ((int64_t)kept[i]->box.width * 100 >=
			(int64_t)m->w.width * 75) {
			full_width = true;
			break;
		}
	}

	if (n >= 5 || full_width) {
		/* Case C: the largest four take the free quadrant nearest
		 * their centre. Tie order: left, then top. */
		qsort(kept, (size_t)n, sizeof(*kept), trad_cmp_area_desc);
		static const int32_t quadrants[4] = {TRAD_TL, TRAD_BL, TRAD_TR,
											 TRAD_BR};
		int32_t take = n < 4 ? n : 4;
		for (i = 0; i < take; i++) {
			TradUnit *u = kept[i];
			int32_t best = TRAD_NONE;
			int64_t bestd = 0;
			for (int32_t k = 0; k < 4; k++) {
				int32_t zone = quadrants[k];
				if (!traditional_zone_free(m, mask, zone))
					continue;
				struct wlr_box q;
				traditional_zone_geometry(m, tag, zone, &q);
				int64_t qx = q.x + q.width / 2;
				int64_t qy = q.y + q.height / 2;
				int64_t dx = u->cx - qx, dy = u->cy - qy;
				int64_t d = dx * dx + dy * dy;
				if (best == TRAD_NONE || d < bestd) {
					best = zone;
					bestd = d;
				}
			}
			if (best != TRAD_NONE)
				trad_assign_zone(m, mask, u, best);
		}
		free(kept);
		return;
	}

	/* Case B: keep the shape, left and right halves. */
	int32_t middle = m->m.x + m->m.width / 2;
	TradUnit **left = calloc((size_t)n, sizeof(*left));
	TradUnit **right = calloc((size_t)n, sizeof(*right));
	if (!left || !right) {
		free(left);
		free(right);
		free(kept);
		return;
	}
	int32_t nl = 0, nr = 0;
	for (i = 0; i < n; i++) {
		if (kept[i]->cx < middle)
			left[nl++] = kept[i];
		else
			right[nr++] = kept[i];
	}
	qsort(left, (size_t)nl, sizeof(*left), trad_cmp_cy);
	qsort(right, (size_t)nr, sizeof(*right), trad_cmp_cy);
	trad_assign_side(m, mask, left, nl, true);
	trad_assign_side(m, mask, right, nr, false);

	free(left);
	free(right);
	free(kept);
}

/* Float units have already been floated at this point. Snap the chosen ones
 * directly: this never pushes an occupant out, and units without a free
 * zone stay floating. */
static void trad_apply_snap(Monitor *m, uint32_t tag, TradSnap *snap) {
	if (!snap || !snap->units)
		return;

	trad_classify(m, tag, m->tagset[m->seltags] & TAGMASK, snap);

	for (int32_t i = 0; i < snap->count; i++) {
		TradUnit *u = &snap->units[i];
		if (u->maximize) {
			client_set_maximize_screen(u->c, 1, false);
		} else if (u->zone != TRAD_NONE) {
			struct wlr_box box;
			traditional_zone_geometry(m, tag, u->zone, &box);
			resize(u->c, box, (ResizeOpts){.interact = 0});
		}
	}
}

/* After an auto-snap, the stacking on the view, bottom to top, is:
 *   1. the windows that snapped or maximized in this pass;
 *   2. the leftovers (this pass's floats), in their r1 order;
 *   3. the windows that were already floating before the switch, in the
 *      order they had among themselves.
 * Every raise goes through `client_raise_group_tree`, so a window's title bar
 * (and its group's strip) comes with it. Focus is never changed here. */
static void trad_raise_stacking(TradSnap *snap) {
	TradUnit **bottom = NULL, **floats = NULL;
	TradPreFloat **pref = NULL;
	int32_t nb = 0, nf = 0, np = 0, i, j;

	if (!snap)
		return;

	if (snap->units && snap->count > 0) {
		bottom = calloc((size_t)snap->count, sizeof(*bottom));
		floats = calloc((size_t)snap->count, sizeof(*floats));
		if (bottom && floats) {
			for (i = 0; i < snap->count; i++) {
				TradUnit *u = &snap->units[i];
				Client *c = u->c;
				if (u->maximize || u->zone != TRAD_NONE) {
					bottom[nb++] = u;
				} else if (c && c->isfloating && !c->ismaximizescreen &&
						   !c->isfullscreen &&
						   c->trad_zone == TRAD_NONE) {
					floats[nf++] = u;
				}
			}
		}
	}

	if (snap->prefloats && snap->prefloat_count > 0) {
		pref = calloc((size_t)snap->prefloat_count, sizeof(*pref));
		if (pref) {
			for (i = 0; i < snap->prefloat_count; i++)
				pref[np++] = &snap->prefloats[i];
		}
	}

	/* Bottom of the focus stack first: a higher rank is further down. */
	for (i = 0; i < nb; i++) {
		for (j = i + 1; j < nb; j++) {
			if (bottom[j]->rank > bottom[i]->rank) {
				TradUnit *t = bottom[i];
				bottom[i] = bottom[j];
				bottom[j] = t;
			}
		}
	}
	for (i = 0; i < nf; i++) {
		for (j = i + 1; j < nf; j++) {
			if (floats[j]->rank > floats[i]->rank) {
				TradUnit *t = floats[i];
				floats[i] = floats[j];
				floats[j] = t;
			}
		}
	}
	for (i = 0; i < np; i++) {
		for (j = i + 1; j < np; j++) {
			if (pref[j]->rank > pref[i]->rank) {
				TradPreFloat *t = pref[i];
				pref[i] = pref[j];
				pref[j] = t;
			}
		}
	}

	for (i = 0; i < nb; i++)
		client_raise_group_tree(bottom[i]->c);
	for (i = 0; i < nf; i++)
		client_raise_group_tree(floats[i]->c);
	for (i = 0; i < np; i++)
		client_raise_group_tree(pref[i]->c);

	free(bottom);
	free(floats);
	free(pref);
}

/* ------------------------------------------------------------------ */
/* Sync on layout changes                                              */
/* ------------------------------------------------------------------ */

/* Squeezed windows grow back once their space is free again, on the visible
 * view of `m`: a quadrant whose side's other quadrant is free becomes the
 * half; a window that was maximized before the fill shrank it maximizes
 * again once nothing else is snapped or maximized on the view. Pushed-out
 * windows have already had their turn. Not while a grab is alive: a window
 * being dragged out of its zone would make its neighbour jump mid-drag.
 * Part of traditional_auto_fill: off, nothing grows back. */
static void traditional_grow_back(Monitor *m) {
	if (!m || server.grab_client || !config.traditional_auto_fill)
		return;
	uint32_t tag = m->tagset[m->seltags] & TAGMASK;
	bool changed = true;

	for (int32_t pass = 0; changed && pass < 8; pass++) {
		changed = false;
		Client *c = NULL;
		wl_list_for_each(c, &server.clients, link) {
			if (c->trad_grow_zone == TRAD_NONE ||
				!traditional_zone_visible(c, m, tag) || c->isglobal ||
				!VISIBLEON(c, m) || !traditional_holds_zone(c))
				continue;

			if (c->trad_grow_zone == TRAD_MAX) {
				bool alone = !traditional_maximized_client(m, tag, c);
				Client *o = NULL;
				wl_list_for_each(o, &server.clients, link) {
					if (o != c && traditional_zone_visible(o, m, tag) &&
						traditional_holds_zone(o)) {
						alone = false;
						break;
					}
				}
				if (alone) {
					/* Back to how it was: maximized, with its own floating
					 * size for a later un-maximize. */
					c->trad_zone = TRAD_NONE;
					c->trad_grow_zone = TRAD_NONE;
					if (c->trad_float_geom.width > 0 &&
						c->trad_float_geom.height > 0) {
						struct wlr_box box = c->trad_float_geom;
						traditional_clamp_to_monitor(m, &box);
						c->float_geom = box;
					}
					client_set_maximize_screen(c, 1, false);
					changed = true;
					continue;
				}
			}

			int32_t z = c->trad_zone;
			bool left = z == TRAD_TL || z == TRAD_BL;
			bool right = z == TRAD_TR || z == TRAD_BR;
			if (!left && !right) {
				/* Already a half: a half target is reached. */
				if (c->trad_grow_zone != TRAD_MAX)
					c->trad_grow_zone = TRAD_NONE;
				continue;
			}
			int32_t half = left ? TRAD_LEFT : TRAD_RIGHT;
			if (c->trad_grow_zone != TRAD_MAX && c->trad_grow_zone != half)
				continue;
			int32_t other = z == TRAD_TL   ? TRAD_BL
							: z == TRAD_BL ? TRAD_TL
							: z == TRAD_TR ? TRAD_BR
										   : TRAD_TR;
			if (!traditional_zone_free(m, tag, other))
				continue;
			c->trad_zone = half;
			if (c->trad_grow_zone != TRAD_MAX)
				c->trad_grow_zone = TRAD_NONE;
			trad_forget_covered(c, half);
			changed = true;
		}
	}
}

void traditional_sync_view(Monitor *m) {
	static int32_t syncing;
	Client *c = NULL;
	TradSnap snap = {0};

	if (syncing || !m || m->iscleanuping || !m->pertag || m->isoverview ||
		!m->wlr_output->enabled)
		return;

	uint32_t tag = get_mon_curtag(m);
	int32_t layout = m->pertag->ltidxs[tag]->id;
	int32_t last = m->pertag->trad_last_layout[tag];
	bool entered = layout == TRADITIONAL && last >= 0 && last != TRADITIONAL;

	/* Snapshot the tiled views before the float pass below moves them. */
	if (entered) {
		trad_snapshot_units(m, &snap);
		trad_snapshot_prefloats(m, &snap);
	}

	if (layout == TRADITIONAL) {
		/* Every ordinary visible window floats; maximized and fullscreen
		 * windows keep their state and stay covered as they are. */
		wl_list_for_each(c, &server.clients, link) {
			if (c->mon != m || c->iskilling || !VISIBLEON(c, m))
				continue;
			if (c->isminimized || c->isfullscreen || c->ismaximizescreen)
				continue;
			if (c == server.grab_client || c->drag_to_tile)
				continue;
			if (!c->isfloating) {
				c->trad_floated = true;
				syncing++;
				client_set_floating(c, 1, false);
				syncing--;
			}
			if (c->trad_zone == TRAD_NONE && c->float_geom.width > 0 &&
				c->float_geom.height > 0)
				c->trad_float_geom = c->float_geom;
		}
		/* A real switch into `traditional`: snap the snapshot units into
		 * the matching zones. Runs once; the next sync sees `last` as
		 * TRADITIONAL. */
		if (entered)
			trad_apply_snap(m, tag, &snap);
		/* A window keeps its zone only when no other window blocks it
		 * (moved-in windows whose zone is taken here float instead). */
		wl_list_for_each(c, &server.clients, link) {
			if (c->mon != m || c->iskilling || c->isminimized ||
				!VISIBLEON(c, m) || !traditional_holds_zone(c))
				continue;
			uint32_t mask = traditional_zone_mask(c->trad_zone);
			Client *o = NULL;
			wl_list_for_each(o, &server.clients, link) {
				if (o == c || o->mon != m || o->iskilling ||
					o->isminimized || !VISIBLEON(o, m) ||
					!traditional_holds_zone(o))
					continue;
				if (traditional_zone_mask(o->trad_zone) & mask) {
					traditional_float_window(c);
					break;
				}
			}
		}
		traditional_check_ratios(m, tag);
	} else {
		/* Left `traditional`: snapped windows and windows floated only by
		 * `traditional` join the tiling; their zones are forgotten. */
		wl_list_for_each(c, &server.clients, link) {
			if (c->mon != m || c->iskilling || !VISIBLEON(c, m))
				continue;
			/* A dragged window's drop decides its fate; do not untile it
			 * (and forget its `traditional` origin) mid-grab. */
			if (c == server.grab_client)
				continue;
			if (!c->trad_floated && c->trad_zone == TRAD_NONE)
				continue;
			c->trad_floated = false;
			c->trad_zone = TRAD_NONE;
			c->trad_grow_zone = TRAD_NONE;
			if (c->isfloating) {
				syncing++;
				client_set_floating(c, 0, false);
				syncing--;
			}
		}
		traditional_check_ratios(m, tag);
	}

	/* Remember this tag's layout for the next sync. -1 stays -1 until the
	 * tag's first sync, so a first view never auto-snaps. */
	m->pertag->trad_last_layout[tag] = layout;

	/* Pushed-out windows return once their zone frees again. Guarded so the
	 * arrange this can trigger does not re-enter the whole pass. */
	syncing++;
	traditional_restore_pushed(m);
	if (layout == TRADITIONAL)
		traditional_grow_back(m);
	syncing--;

	/* After the rest of the pass has settled (a restore can focus and lift
	 * its window), put this pass's leftover floats above the snapped and
	 * maximized ones, and windows that were already floating above both. */
	if (entered)
		trad_raise_stacking(&snap);
	free(snap.units);
	free(snap.prefloats);
}

/* ------------------------------------------------------------------ */
/* Arrange                                                             */
/* ------------------------------------------------------------------ */

void traditional(Monitor *m) {
	uint32_t tag = get_mon_curtag(m);
	Client *c = NULL;

	wl_list_for_each(c, &server.clients, link) {
		if (c->mon != m || c->iskilling || c->isminimized ||
			!VISIBLEON(c, m))
			continue;
		/* Floating windows are left alone; maximized and fullscreen
		 * windows are handled by their own paths (reset_maximizescreen_-
		 * size and the fullscreen resize). */
		if (c->trad_zone == TRAD_NONE || c->isfloating == 0 ||
			c->ismaximizescreen || c->isfullscreen)
			continue;
		struct wlr_box box;
		traditional_zone_geometry(m, tag, c->trad_zone, &box);
		resize(c, box, (ResizeOpts){.interact = 0});
	}
}

/* ------------------------------------------------------------------ */
/* Live preview (monitor-owned)                                        */
/* ------------------------------------------------------------------ */

void traditional_show_preview(Monitor *m, int32_t zone) {
	if (!m)
		return;
	if (zone == TRAD_NONE) {
		traditional_hide_preview(m);
		return;
	}
	if (!m->trad_preview) {
		m->trad_preview = wlr_scene_rect_create(server.layers[LyrFloat], 0, 0,
												config.dropcolor);
		wlr_scene_node_set_enabled(&m->trad_preview->node, false);
	}
	struct wlr_box box;
	if (zone == TRAD_MAX) {
		/* Same box client_set_maximize_screen uses. */
		box.x = m->w.x + m->gappoh;
		box.y = m->w.y + m->gappov;
		box.width = m->w.width - 2 * m->gappoh;
		box.height = m->w.height - 2 * m->gappov;
	} else {
		traditional_zone_geometry(m, get_mon_curtag(m), zone, &box);
	}
	wlr_scene_rect_set_color(m->trad_preview, config.dropcolor);
	wlr_scene_node_set_position(&m->trad_preview->node, box.x, box.y);
	wlr_scene_rect_set_size(m->trad_preview,
							box.width > 0 ? box.width : 0,
							box.height > 0 ? box.height : 0);
	wlr_scene_node_raise_to_top(&m->trad_preview->node);
	wlr_scene_node_set_enabled(&m->trad_preview->node, true);
}

void traditional_hide_preview(Monitor *m) {
	if (m && m->trad_preview && m->trad_preview->node.enabled)
		wlr_scene_node_set_enabled(&m->trad_preview->node, false);
}

/* Hide the preview everywhere except `keep` (NULL hides them all), so a
 * preview can never be stranded on a monitor the drag has left. */
void traditional_hide_previews(Monitor *keep) {
	Monitor *m = NULL;
	wl_list_for_each(m, &server.monitors, link) {
		if (m != keep)
			traditional_hide_preview(m);
	}
}
