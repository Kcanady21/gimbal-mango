/* Gimbal (O4a): tag previews for bars. Local patch, branch
 * local/bar-workspaces.
 *
 * Each monitor keeps one small picture per tag, taken when it switches away
 * from that tag (and refreshed for the current tag when its preview is
 * asked for). `tagpreview,<tag>` shows that picture in a card just below the
 * pointer; `tagpreview,0` hides it. The card also hides by itself after 3 s
 * without a new request, on any button press, when an overview opens and
 * when the pointer leaves the bar that asked for it. Hidden tags are never
 * rendered on the fly: a tag never shown since login says so. */
#include "mango/draw/tag-preview.h"
#include "mango/animation/client.h"
#include "mango/common/scene_node.h"
#include "mango/common/server.h"
#include "mango/common/util.h"
#include "mango/config/parse.h"
#include "mango/dispatch/bind.h"
#include "mango/draw/text-node.h"
#include "mango/manage/client.h"
#include "mango/manage/layer.h"
#include "mango/manage/misc.h"
#include "mango/manage/monitor.h"
#include <drm_fourcc.h>
#include <math.h>
#include <pixman.h>
#include <scenefx/types/wlr_scene.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#define TP_RADIUS 10
#define TP_BORDER 2
#define TP_GAP 18 /* between the pointer and the card */
#define TP_TIMEOUT_MS 3000
#define TP_MAX_OWNED 128

/* ---------- snapshots ---------- */

static const struct wlr_drm_format *tp_pick_format(void) {
	uint32_t caps = server.allocator->buffer_caps;
	const struct wlr_drm_format_set *formats =
		wlr_renderer_get_texture_formats(server.renderer, caps);
	if (!formats)
		return NULL;
	static const uint32_t candidates[] = {
		DRM_FORMAT_ARGB8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB8888,
		DRM_FORMAT_XBGR8888, DRM_FORMAT_RGBA8888, DRM_FORMAT_BGRA8888,
	};
	for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		const struct wlr_drm_format *format =
			wlr_drm_format_set_get(formats, candidates[i]);
		if (format)
			return format;
	}
	return NULL;
}

struct tp_render {
	struct wlr_render_pass *pass;
	Monitor *m;
	double kx, ky; /* logical -> buffer pixels */
	pixman_region32_t clip;
	struct wlr_texture *owned[TP_MAX_OWNED];
	int owned_count;
};

static void tp_render_buffer(struct wlr_scene_buffer *scene_buffer, int lx,
							 int ly, struct tp_render *r) {
	if (!scene_buffer->buffer)
		return;
	struct wlr_scene_surface *scene_surface =
		wlr_scene_surface_try_from_buffer(scene_buffer);
	struct wlr_client_buffer *client_buffer =
		wlr_client_buffer_get(scene_buffer->buffer);
	struct wlr_texture *texture = client_buffer ? client_buffer->texture : NULL;
	bool owned = false;
	if (!texture && scene_buffer->WLR_PRIVATE.texture)
		texture = scene_buffer->WLR_PRIVATE.texture;
	if (!texture && scene_surface && scene_surface->surface->buffer &&
		scene_surface->surface->buffer->texture)
		texture = scene_surface->surface->buffer->texture;
	if (!texture) {
		if (r->owned_count >= TP_MAX_OWNED)
			return;
		texture =
			wlr_texture_from_buffer(server.renderer, scene_buffer->buffer);
		owned = true;
	}
	if (!texture)
		return;
	if (owned)
		r->owned[r->owned_count++] = texture;

	int width = scene_buffer->dst_width > 0 ? scene_buffer->dst_width
											: scene_buffer->buffer->width;
	int height = scene_buffer->dst_height > 0 ? scene_buffer->dst_height
											  : scene_buffer->buffer->height;
	struct wlr_box dst = {
		.x = (int)lround((lx - r->m->m.x) * r->kx),
		.y = (int)lround((ly - r->m->m.y) * r->ky),
		.width = MANGO_MAX(1, (int)lround(width * r->kx)),
		.height = MANGO_MAX(1, (int)lround(height * r->ky)),
	};
	struct wlr_fbox src = scene_buffer->src_box;
	if (src.width <= 0 || src.height <= 0)
		src = (struct wlr_fbox){0, 0, scene_buffer->buffer->width,
								scene_buffer->buffer->height};
	if (!client_source_box_clamp(&src, texture->width, texture->height))
		return;
	float alpha = scene_buffer->opacity;
	struct wlr_linux_drm_syncobj_surface_v1_state *syncobj =
		scene_surface
			? wlr_linux_drm_syncobj_v1_get_surface_state(scene_surface->surface)
			: NULL;
	wlr_render_pass_add_texture(
		r->pass,
		&(struct wlr_render_texture_options){
			.texture = texture,
			.src_box = src,
			.dst_box = dst,
			.alpha = &alpha,
			.clip = &r->clip,
			.transform = scene_buffer->transform,
			.filter_mode = WLR_SCALE_FILTER_BILINEAR,
			.blend_mode = WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
			.wait_timeline = syncobj ? syncobj->acquire_timeline : NULL,
			.wait_point = syncobj ? syncobj->acquire_point : 0,
		});
}

static void tp_render_rect(struct wlr_scene_rect *rect, int lx, int ly,
						   struct tp_render *r) {
	if (rect->width <= 0 || rect->height <= 0 || rect->color[3] <= 0.0f)
		return;
	struct wlr_box box = {
		.x = (int)lround((lx - r->m->m.x) * r->kx),
		.y = (int)lround((ly - r->m->m.y) * r->ky),
		.width = MANGO_MAX(1, (int)lround(rect->width * r->kx)),
		.height = MANGO_MAX(1, (int)lround(rect->height * r->ky)),
	};
	wlr_render_pass_add_rect(
		r->pass, &(struct wlr_render_rect_options){
					 .box = box,
					 .color = {rect->color[0], rect->color[1], rect->color[2],
							   rect->color[3]},
					 .clip = &r->clip,
					 .blend_mode = WLR_RENDER_BLEND_MODE_PREMULTIPLIED,
				 });
}

static void tp_walk(struct wlr_scene_node *node, int x, int y,
					struct tp_render *r) {
	if (!node->enabled)
		return;
	x += node->x;
	y += node->y;
	switch (node->type) {
	case WLR_SCENE_NODE_TREE: {
		struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
		struct wlr_scene_node *child;
		wl_list_for_each(child, &tree->children, link) tp_walk(child, x, y, r);
		break;
	}
	case WLR_SCENE_NODE_BUFFER:
		tp_render_buffer(wlr_scene_buffer_from_node(node), x, y, r);
		break;
	case WLR_SCENE_NODE_RECT:
		tp_render_rect(wlr_scene_rect_from_node(node), x, y, r);
		break;
	default: /* scenefx shadows and blur: not in a preview */
		break;
	}
}

static bool tp_can_snapshot(Monitor *m) {
	return config.tag_preview && m && m->wlr_output && m->wlr_output->enabled &&
		   !m->isoverview && !m->is_ws_overview && !m->iscleanuping &&
		   server.renderer && server.allocator;
}

static uint32_t tp_current_tag(Monitor *m) {
	uint32_t tags = m->tagset[m->seltags] & TAGMASK;
	if (!tags || (tags & (tags - 1)))
		return 0; /* nothing, or several tags at once */
	return (uint32_t)__builtin_ctz(tags) + 1;
}

/* Render what m shows now (without the bars and overlays above windows)
 * into a small buffer. */
static struct wlr_buffer *tp_render_monitor(Monitor *m) {
	float out_scale = m->wlr_output->scale > 0.0f ? m->wlr_output->scale : 1.0f;
	int width = MANGO_MAX(
		1, (int)lround(m->m.width * config.tag_preview_scale * out_scale));
	int height = MANGO_MAX(
		1, (int)lround(m->m.height * config.tag_preview_scale * out_scale));
	const struct wlr_drm_format *format = tp_pick_format();
	if (!format)
		return NULL;
	struct wlr_buffer *buffer =
		wlr_allocator_create_buffer(server.allocator, width, height, format);
	if (!buffer)
		return NULL;
	struct wlr_render_pass *pass =
		wlr_renderer_begin_buffer_pass(server.renderer, buffer, NULL);
	if (!pass) {
		wlr_buffer_drop(buffer);
		return NULL;
	}

	struct tp_render r = {
		.pass = pass,
		.m = m,
		.kx = (double)width / MANGO_MAX(1, m->m.width),
		.ky = (double)height / MANGO_MAX(1, m->m.height),
	};
	pixman_region32_init_rect(&r.clip, 0, 0, width, height);
	wlr_render_pass_add_rect(
		pass, &(struct wlr_render_rect_options){
				  .box = {0, 0, width, height},
				  .color = {config.rootcolor[0], config.rootcolor[1],
							config.rootcolor[2], 1.0f},
				  .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
			  });

	/* Wallpaper, bottom layer-shell surfaces and the windows: everything
	 * under the bars. */
	static const int layers[] = {LyrBg,		  LyrBottom, LyrTile,
								 LyrMaximize, LyrFloat,	 LyrFullscreen};
	for (size_t i = 0; i < sizeof(layers) / sizeof(layers[0]); i++) {
		struct wlr_scene_node *wrap = &server.layers_wrap[layers[i]]->node;
		int px = 0, py = 0;
		if (wrap->parent)
			wlr_scene_node_coords(&wrap->parent->node, &px, &py);
		tp_walk(wrap, px, py, &r);
	}

	bool ok = wlr_render_pass_submit(pass);
	pixman_region32_fini(&r.clip);
	for (int i = 0; i < r.owned_count; i++)
		wlr_texture_destroy(r.owned[i]);
	if (!ok) {
		wlr_buffer_drop(buffer);
		return NULL;
	}
	return buffer;
}

void tag_preview_snapshot_current(Monitor *m) {
	if (!tp_can_snapshot(m))
		return;
	uint32_t tag = tp_current_tag(m);
	if (!tag || tag > 32)
		return;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	struct wlr_buffer *buffer = tp_render_monitor(m);
	if (!buffer)
		return;
	if (m->tag_snapshot[tag - 1])
		wlr_buffer_drop(m->tag_snapshot[tag - 1]);
	m->tag_snapshot[tag - 1] = buffer;
	clock_gettime(CLOCK_MONOTONIC, &t1);
	wlr_log(WLR_DEBUG, "tag preview: %s tag %u snapshot %.2f ms",
			m->wlr_output->name, tag,
			(t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
}

/* ---------- the card ---------- */

static struct {
	struct wlr_scene_tree *tree;
	struct wlr_scene_rect *border;
	struct wlr_scene_rect *bg;
	struct wlr_scene_buffer *image;
	MangoJumpLabel *label;
	Monitor *m;
	uint32_t tag;
	struct wlr_box bar_box; /* the bar that asked, layout coordinates */
	bool bar_box_valid;
	struct wl_event_source *timer;
} tp;

static void tp_set_rect(struct wlr_scene_rect *rect, const float color[4],
						int32_t radius, int32_t x, int32_t y, int32_t w,
						int32_t h) {
	float pre[4] = {color[0] * color[3], color[1] * color[3],
					color[2] * color[3], color[3]};
	wlr_scene_rect_set_color(rect, pre);
	wlr_scene_rect_set_corner_radii(rect, corner_radii_all(radius));
	wlr_scene_node_set_position(&rect->node, x, y);
	wlr_scene_rect_set_size(rect, MANGO_MAX(0, w), MANGO_MAX(0, h));
}

void tag_preview_hide(void) {
	if (tp.timer) {
		wl_event_source_remove(tp.timer);
		tp.timer = NULL;
	}
	if (!tp.tree)
		return;
	if (tp.label)
		mango_jump_label_node_destroy(tp.label);
	tp.label = NULL;
	wlr_scene_node_destroy(&tp.tree->node);
	tp.tree = NULL;
	tp.border = NULL;
	tp.bg = NULL;
	tp.image = NULL;
	tp.m = NULL;
	tp.tag = 0;
	tp.bar_box_valid = false;
}

static int tp_timeout(void *data) {
	(void)data;
	tag_preview_hide(); /* also removes this timer */
	return 0;
}

static bool tp_tag_has_windows(Monitor *m, uint32_t bit) {
	Client *c;
	wl_list_for_each(c, &server.clients, link) {
		if (c->mon == m && !c->iskilling && !c->isglobal &&
			!client_is_unmanaged(c) && (c->tags & bit))
			return true;
	}
	return false;
}

static void tp_show(uint32_t tag) {
	Monitor *m = monitor_at_point(server.cursor->x, server.cursor->y);
	if (!m || !m->wlr_output || m->isoverview || m->is_ws_overview)
		return;
	uint32_t bit = 1u << (tag - 1);

	/* The bar that asked: the card goes once the pointer leaves it. */
	LayerSurface *layer = NULL;
	node_at_point(server.cursor->x, server.cursor->y, NULL, NULL, &layer, NULL,
				  NULL, NULL);

	if (tp_current_tag(m) == tag)
		tag_preview_snapshot_current(m);

	tag_preview_hide();
	tp.m = m;
	tp.tag = tag;
	if (layer && layer->mon == m) {
		tp.bar_box = layer->geom;
		tp.bar_box_valid = tp.bar_box.width > 0 && tp.bar_box.height > 0;
	}

	int32_t card_w =
		MANGO_MAX(64, (int32_t)lround(m->m.width * config.tag_preview_scale));
	int32_t card_h =
		MANGO_MAX(36, (int32_t)lround(m->m.height * config.tag_preview_scale));
	int32_t inner_w = card_w - 2 * TP_BORDER;
	int32_t inner_h = card_h - 2 * TP_BORDER;

	tp.tree = wlr_scene_tree_create(server.layers[LyrOverlay]);
	if (!tp.tree)
		return;
	mango_scene_node_set_ignore_hit(&tp.tree->node, true);
	tp.border = wlr_scene_rect_create(tp.tree, 1, 1, (float[4]){0});
	tp.bg = wlr_scene_rect_create(tp.tree, 1, 1, (float[4]){0});
	tp_set_rect(tp.border, config.focuscolor, TP_RADIUS, 0, 0, card_w, card_h);
	float bg[4] = {config.rootcolor[0], config.rootcolor[1],
				   config.rootcolor[2], 1.0f};
	tp_set_rect(tp.bg, bg, TP_RADIUS - TP_BORDER, TP_BORDER, TP_BORDER, inner_w,
				inner_h);

	struct wlr_buffer *snapshot = m->tag_snapshot[tag - 1];
	bool has_windows = tp_tag_has_windows(m, bit);
	if (has_windows && snapshot) {
		tp.image = wlr_scene_buffer_create(tp.tree, snapshot);
		if (tp.image) {
			wlr_scene_buffer_set_dest_size(tp.image, inner_w, inner_h);
			wlr_scene_buffer_set_filter_mode(tp.image,
											 WLR_SCALE_FILTER_BILINEAR);
			wlr_scene_buffer_set_corner_radii(
				tp.image, corner_radii_all(TP_RADIUS - TP_BORDER));
			wlr_scene_node_set_position(&tp.image->node, TP_BORDER, TP_BORDER);
		}
	} else {
		char text[64];
		snprintf(text, sizeof(text),
				 has_windows ? "Workspace %u: no preview yet"
							 : "Workspace %u is empty",
				 tag);
		DecorateDrawData d = config.tabbardata;
		memset(d.bg_color, 0, sizeof(d.bg_color));
		memset(d.focus_bg_color, 0, sizeof(d.focus_bg_color));
		memset(d.border_color, 0, sizeof(d.border_color));
		if (!d.font_desc)
			d.font_desc = "Adwaita Sans 11";
		d.border_width = 0;
		d.corner_radius = 0;
		d.padding_x = 12;
		d.padding_y = 6;
		tp.label = mango_jump_label_node_create(tp.tree, d);
		if (tp.label) {
			float scale =
				m->wlr_output->scale > 0.0f ? m->wlr_output->scale : 1.0f;
			mango_jump_label_node_update(tp.label, text, scale);
			wlr_scene_node_set_position(
				&tp.label->scene->node,
				MANGO_MAX(TP_BORDER, (card_w - tp.label->logical_width) / 2),
				MANGO_MAX(TP_BORDER, (card_h - tp.label->logical_height) / 2));
		}
	}

	/* Just below the pointer (above it when the bar is at the bottom),
	 * kept on the monitor. */
	int32_t x = (int32_t)lround(server.cursor->x) - card_w / 2;
	int32_t y = (int32_t)lround(server.cursor->y) + TP_GAP;
	if (y + card_h > m->m.y + m->m.height)
		y = (int32_t)lround(server.cursor->y) - TP_GAP - card_h;
	x = MANGO_MAX(m->m.x, MANGO_MIN(x, m->m.x + m->m.width - card_w));
	y = MANGO_MAX(m->m.y, MANGO_MIN(y, m->m.y + m->m.height - card_h));
	wlr_scene_node_set_position(&tp.tree->node, x, y);
	wlr_scene_node_raise_to_top(&tp.tree->node);

	tp.timer = wl_event_loop_add_timer(server.event_loop, tp_timeout, NULL);
	if (tp.timer)
		wl_event_source_timer_update(tp.timer, TP_TIMEOUT_MS);
}

int32_t tag_preview(const Arg *arg) {
	uint32_t tag = arg->ui;
	if (!config.tag_preview || !tag || tag > (uint32_t)config.tag_num ||
		tag > 32) {
		tag_preview_hide();
		return 0;
	}
	tp_show(tag);
	return 0;
}

void tag_preview_pointer_motion(void) {
	if (!tp.tree || !tp.bar_box_valid)
		return;
	double x = server.cursor->x, y = server.cursor->y;
	if (x < tp.bar_box.x || x >= tp.bar_box.x + tp.bar_box.width ||
		y < tp.bar_box.y || y >= tp.bar_box.y + tp.bar_box.height)
		tag_preview_hide();
}

void tag_preview_monitor_destroy(Monitor *m) {
	if (!m)
		return;
	if (tp.m == m)
		tag_preview_hide();
	for (int i = 0; i < 32; i++) {
		if (m->tag_snapshot[i]) {
			wlr_buffer_drop(m->tag_snapshot[i]);
			m->tag_snapshot[i] = NULL;
		}
	}
}
