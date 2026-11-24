/* Compositor-drawn window menu: Close / Maximize / Minimize / Float for one
 * client. Local patch (branch local/window-menu). Drawn in the tab bar's
 * colors and font, on the special overlay layer; hover highlights an item,
 * a click outside or Escape closes it. */
#include "mango/draw/window-menu.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/dispatch/bind.h"
#include "mango/draw/text-node.h"
#include "mango/manage/client.h"
#include "mango/layout/traditional.h"
#include "mango/manage/monitor.h"
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

enum { WM_CLOSE, WM_MAXIMIZE, WM_MINIMIZE, WM_FLOAT, WM_COUNT };

#define WM_PAD 4		 /* panel inner padding */
#define WM_MIN_WIDTH 150 /* logical px */
#define WM_RADIUS 8
#define WM_ITEM_RADIUS 5

static struct {
	Client *c;
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *border;
	struct wlr_scene_rect *bg;
	struct wlr_scene_rect *row[WM_COUNT];
	MangoJumpLabel *label[WM_COUNT];
	int32_t x, y, w, h; /* layout coordinates */
	int32_t row_h;
	int hover;
	int items[WM_COUNT]; /* visible item ids, in display order */
	int n_items;
} wm = {.hover = -1};

static void set_rect(struct wlr_scene_rect *rect, const float color[4],
					 int32_t radius, int32_t x, int32_t y, int32_t w,
					 int32_t h) {
	float pre[4] = {color[0] * color[3], color[1] * color[3],
					color[2] * color[3], color[3]};
	wlr_scene_rect_set_color(rect, pre);
	wlr_scene_rect_set_corner_radii(rect, corner_radii_all(radius));
	wlr_scene_node_set_position(&rect->node, x, y);
	wlr_scene_rect_set_size(rect, w > 0 ? w : 0, h > 0 ? h : 0);
}

static void apply_hover(void) {
	static const float clear[4] = {0, 0, 0, 0};
	for (int i = 0; i < wm.n_items; i++) {
		bool on = i == wm.hover;
		set_rect(wm.row[wm.items[i]], on ? config.tabbardata.focus_bg_color
										 : clear,
				 WM_ITEM_RADIUS, WM_PAD, WM_PAD + i * wm.row_h, wm.w - 2 * WM_PAD,
				 wm.row_h);
		mango_jump_label_node_set_focus(wm.label[wm.items[i]], on);
	}
}

bool window_menu_is_active(void) { return wm.tree != NULL; }

Client *window_menu_client(void) { return wm.tree ? wm.c : NULL; }

void window_menu_close(void) {
	if (!wm.tree)
		return;
	Client *c = wm.c;

	for (int i = 0; i < WM_COUNT; i++) {
		mango_jump_label_node_destroy(wm.label[i]);
		wm.label[i] = NULL;
	}
	wlr_scene_node_destroy(&wm.tree->node);
	wm.tree = NULL;
	wm.c = NULL;
	wm.hover = -1;
	wm.n_items = 0;

	/* The menu kept the window's title bar open. */
	if (c) {
		client_group_bar_schedule_hide(c);
	}
}

void window_menu_client_gone(Client *c) {
	if (wm.tree && wm.c == c)
		window_menu_close();
}

void window_menu_open(Client *c, double lx, double ly) {
	window_menu_close();
	if (!c || c->iskilling || !c->mon)
		return;

	Monitor *m = monitor_at_point(lx, ly);
	if (!m)
		m = c->mon;
	float scale = m->wlr_output ? m->wlr_output->scale : 1.0f;

	const char *text[WM_COUNT] = {
		[WM_CLOSE] = "Close",
		[WM_MAXIMIZE] = c->ismaximizescreen ? "Restore" : "Maximize",
		[WM_MINIMIZE] = "Minimize",
		[WM_FLOAT] = c->trad_zone != TRAD_NONE
						 ? "Unsnap"
						 : (c->isfloating ? "Tile" : "Float"),
	};

	/* In `traditional` an ordinary floating window can neither float nor
	 * tile: hide the item. A snapped window gets the Unsnap entry above. */
	bool trad = traditional_is_active(c->mon);
	bool hide_float = trad && c->isfloating && c->trad_zone == TRAD_NONE &&
					  !c->ismaximizescreen && !c->isfullscreen;
	wm.items[0] = WM_CLOSE;
	wm.items[1] = WM_MAXIMIZE;
	wm.items[2] = WM_MINIMIZE;
	wm.items[3] = WM_FLOAT;
	wm.n_items = hide_float ? 3 : WM_COUNT;

	wm.c = c;
	wm.tree = wlr_scene_tree_create(server.layers[LyrSpecialOverlay]);
	wm.border = wlr_scene_rect_create(wm.tree, 1, 1, (float[4]){0});
	wm.bg = wlr_scene_rect_create(wm.tree, 1, 1, (float[4]){0});

	DecorateDrawData d = config.tabbardata;
	memset(d.bg_color, 0, sizeof(d.bg_color));
	memset(d.focus_bg_color, 0, sizeof(d.focus_bg_color));
	/* the label's border rect spans the whole label even at width 0 */
	memset(d.border_color, 0, sizeof(d.border_color));
	if (!d.font_desc)
		d.font_desc = "Adwaita Sans 11";
	d.border_width = 0;
	d.corner_radius = 0;
	d.padding_x = 14;
	d.padding_y = 7;

	int32_t text_w = 0;
	wm.row_h = 0;
	for (int i = 0; i < wm.n_items; i++) {
		int item = wm.items[i];
		wm.row[item] = wlr_scene_rect_create(wm.tree, 1, 1, (float[4]){0});
		wm.label[item] = mango_jump_label_node_create(wm.tree, d);
		mango_jump_label_node_update(wm.label[item], text[item], scale);
		text_w = MANGO_MAX(text_w, wm.label[item]->logical_width);
		wm.row_h = MANGO_MAX(wm.row_h, wm.label[item]->logical_height);
	}
	for (int i = 0; i < wm.n_items; i++)
		wlr_scene_node_set_position(&wm.label[wm.items[i]]->scene->node,
									WM_PAD, WM_PAD + i * wm.row_h);

	wm.w = MANGO_MAX(text_w, WM_MIN_WIDTH) + 2 * WM_PAD;
	wm.h = wm.n_items * wm.row_h + 2 * WM_PAD;

	float bg[4];
	memcpy(bg, config.tabbardata.bg_color, sizeof(bg));
	if (bg[3] < 0.95f)
		bg[3] = 0.95f;
	set_rect(wm.border, config.focuscolor, WM_RADIUS, 0, 0, wm.w, wm.h);
	set_rect(wm.bg, bg, WM_RADIUS - 1, 1, 1, wm.w - 2, wm.h - 2);

	/* Open just below-right of the pointer, kept inside the monitor. */
	int32_t x = (int32_t)lx + 1, y = (int32_t)ly + 1;
	if (x + wm.w > m->m.x + m->m.width)
		x = m->m.x + m->m.width - wm.w;
	if (y + wm.h > m->m.y + m->m.height)
		y = m->m.y + m->m.height - wm.h;
	wm.x = MANGO_MAX(x, m->m.x);
	wm.y = MANGO_MAX(y, m->m.y);
	wlr_scene_node_set_position(&wm.tree->node, wm.x, wm.y);

	wm.hover = -1;
	apply_hover();
}

static int item_at(double lx, double ly) {
	if (!wm.tree || wm.row_h <= 0)
		return -1;
	double x = lx - wm.x, y = ly - wm.y - WM_PAD;
	if (x < 0 || x >= wm.w || y < 0)
		return -1;
	int i = (int)(y / wm.row_h);
	return i < wm.n_items ? wm.items[i] : -1;
}

static bool inside(double lx, double ly) {
	return wm.tree && lx >= wm.x && lx < wm.x + wm.w && ly >= wm.y &&
		   ly < wm.y + wm.h;
}

static void activate(int item) {
	Client *c = wm.c;
	window_menu_close();
	if (!c || c->iskilling)
		return;

	switch (item) {
	case WM_CLOSE:
		pending_kill_client(c);
		break;
	case WM_MAXIMIZE:
		toggle_maximize_screen(&(Arg){.tc = c});
		break;
	case WM_MINIMIZE:
		minimize_window(&(Arg){.tc = c});
		break;
	case WM_FLOAT:
		toggle_floating(&(Arg){.tc = c});
		break;
	}
}

void window_menu_motion(double lx, double ly) {
	if (!wm.tree)
		return;
	int i = item_at(lx, ly);
	if (i != wm.hover) {
		wm.hover = i;
		apply_hover();
	}
}

bool window_menu_handle_button(uint32_t button, bool pressed) {
	(void)button;
	if (!wm.tree || !pressed)
		return false;

	double lx = server.cursor->x, ly = server.cursor->y;
	if (inside(lx, ly)) {
		int i = item_at(lx, ly);
		if (i >= 0)
			activate(i);
		return true; /* clicks on the menu never reach a window */
	}

	/* Click elsewhere: close and let the click through. */
	window_menu_close();
	return false;
}

bool window_menu_handle_key(uint32_t sym) {
	if (!wm.tree)
		return false;

	switch (sym) {
	case XKB_KEY_Escape:
		window_menu_close();
		return true;
	case XKB_KEY_Up:
		wm.hover = wm.hover <= 0 ? wm.n_items - 1 : wm.hover - 1;
		apply_hover();
		return true;
	case XKB_KEY_Down:
		wm.hover = wm.hover < 0 || wm.hover >= wm.n_items - 1 ? 0 : wm.hover + 1;
		apply_hover();
		return true;
	case XKB_KEY_Return:
	case XKB_KEY_KP_Enter:
		if (wm.hover >= 0)
			activate(wm.hover);
		return true;
	}
	return false;
}
