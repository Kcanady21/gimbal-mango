#include "mango/draw/text-node.h"
#include "mango/common/scene_node.h"
#include "mango/common/util.h"

#include <cairo.h>
#include <drm_fourcc.h>
#include <glib.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/interfaces/wlr_buffer.h>

#if defined(__has_include) && __has_include(<scenefx/types/fx/clipped_region.h>)
#include <scenefx/types/fx/clipped_region.h>
#define TEXT_NODE_CORNER_RADIUS 1
#else
#define TEXT_NODE_CORNER_RADIUS 0
#endif

static GHashTable *font_desc_cache = NULL;

PangoFontDescription *get_cached_font_desc(const char *font_desc) {
	if (!font_desc_cache) {
		font_desc_cache =
			g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
								  (GDestroyNotify)pango_font_description_free);
	}

	PangoFontDescription *desc =
		g_hash_table_lookup(font_desc_cache, font_desc);
	if (!desc) {
		desc = pango_font_description_from_string(font_desc);
		g_hash_table_insert(font_desc_cache, g_strdup(font_desc), desc);
	}
	return desc;
}

void mango_text_global_finish(void) {
	if (font_desc_cache) {
		g_hash_table_destroy(font_desc_cache);
		font_desc_cache = NULL;
	}
	pango_cairo_font_map_set_default(NULL);
}

void text_buffer_destroy(struct wlr_buffer *wlr_buffer) {
	struct mango_text_buffer *buf = wl_container_of(wlr_buffer, buf, base);
	if (buf->surface) {
		cairo_surface_destroy(buf->surface);
	}
	free(buf);
}

bool text_buffer_begin_data_ptr_access(struct wlr_buffer *wlr_buffer,
									   uint32_t flags, void **data,
									   uint32_t *format, size_t *stride) {
	if (flags & WLR_BUFFER_DATA_PTR_ACCESS_WRITE) {
		return false;
	}

	struct mango_text_buffer *buf = wl_container_of(wlr_buffer, buf, base);
	if (!buf->surface) {
		return false;
	}
	*data = cairo_image_surface_get_data(buf->surface);
	*format = DRM_FORMAT_ARGB8888;
	*stride = cairo_image_surface_get_stride(buf->surface);
	return true;
}

void text_buffer_end_data_ptr_access(struct wlr_buffer *wlr_buffer) {}

static const struct wlr_buffer_impl text_buffer_impl = {
	.destroy = text_buffer_destroy,
	.begin_data_ptr_access = text_buffer_begin_data_ptr_access,
	.end_data_ptr_access = text_buffer_end_data_ptr_access,
};

static void rect_apply_radii(struct wlr_scene_rect *rect, const float color[4],
							 struct fx_corner_radii radii, int32_t x, int32_t y,
							 int32_t width, int32_t height) {
	float premultiplied[4] = {
		color[0] * color[3],
		color[1] * color[3],
		color[2] * color[3],
		color[3],
	};
	wlr_scene_rect_set_color(rect, premultiplied);
	if (width < 0)
		width = 0;
	if (height < 0)
		height = 0;
#ifdef TEXT_NODE_CORNER_RADIUS
	wlr_scene_rect_set_corner_radii(rect, radii);
#endif
	wlr_scene_node_set_position(&rect->node, x, y);
	wlr_scene_rect_set_size(rect, width, height);
}

static void rect_apply(struct wlr_scene_rect *rect, const float color[4],
					   int32_t radius, int32_t x, int32_t y, int32_t width,
					   int32_t height) {
	float premultiplied[4] = {
		color[0] * color[3],
		color[1] * color[3],
		color[2] * color[3],
		color[3],
	};
	wlr_scene_rect_set_color(rect, premultiplied);

	if (width < 0) {
		width = 0;
	}
	if (height < 0) {
		height = 0;
	}

#if TEXT_NODE_CORNER_RADIUS
	int32_t limit = (width < height ? width : height) / 2;
	if (radius < 0) {
		radius = limit;
	} else if (radius > limit) {
		radius = limit;
	}
	wlr_scene_rect_set_corner_radii(rect, corner_radii_all(radius));
#endif

	wlr_scene_node_set_position(&rect->node, x, y);
	wlr_scene_rect_set_size(rect, width, height);
}

static void rect_apply_border(struct wlr_scene_rect *rect, const float color[4],
							  int32_t outer_radius, int32_t inner_radius,
							  int32_t border, int32_t width, int32_t height) {
	if (border == 0) {
		wlr_scene_node_set_enabled(&rect->node, false);
		return;
	} else {
		wlr_scene_node_set_enabled(&rect->node, true);
	}

	rect_apply(rect, color, outer_radius, 0, 0, width, height);

#if TEXT_NODE_CORNER_RADIUS
	int32_t inner_w = width - 2 * border;
	int32_t inner_h = height - 2 * border;
	if (border > 0 && inner_w > 0 && inner_h > 0) {
		struct clipped_region clipped = clipped_region_get_default();
		clipped.area = (struct wlr_box){
			.x = border,
			.y = border,
			.width = inner_w,
			.height = inner_h,
		};
		clipped.corners = corner_radii_all(inner_radius);
		wlr_scene_rect_set_clipped_region(rect, clipped);
	} else {
		wlr_scene_rect_set_clipped_region(rect, clipped_region_get_default());
	}
#endif
}

static void layout_configure(PangoLayout *layout, const char *font_desc,
							 const char *text) {
	pango_layout_set_font_description(layout, get_cached_font_desc(font_desc));
	pango_layout_set_text(layout, text, -1);
}

static void measure_init(struct mango_text_measure *measure) {
	measure->surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
	measure->cr = cairo_create(measure->surface);
	measure->context = pango_cairo_create_context(measure->cr);
	measure->layout = pango_layout_new(measure->context);
	measure->scale = 1.0f;
}

static void measure_finish(struct mango_text_measure *measure) {
	if (measure->layout) {
		g_object_unref(measure->layout);
		measure->layout = NULL;
	}
	if (measure->context) {
		g_object_unref(measure->context);
		measure->context = NULL;
	}
	if (measure->cr) {
		cairo_destroy(measure->cr);
		measure->cr = NULL;
	}
	if (measure->surface) {
		cairo_surface_destroy(measure->surface);
		measure->surface = NULL;
	}
}

static void measure_text(struct mango_text_measure *measure,
						 const char *font_desc, const char *text, float scale,
						 int32_t *out_pixel_w, int32_t *out_pixel_h) {
	if (scale <= 0.0f) {
		scale = 1.0f;
	}
	if (measure->scale != scale) {
		pango_cairo_context_set_resolution(measure->context, 96.0 * scale);
		measure->scale = scale;
	}

	layout_configure(measure->layout, font_desc, text);
	pango_layout_get_pixel_size(measure->layout, out_pixel_w, out_pixel_h);
}

static char *text_ellipsize_line(struct mango_text_measure *measure,
								 const char *font_desc, const char *text,
								 float scale, int32_t max_pixel_w) {
	int32_t pixel_w = 0, pixel_h = 0;
	int32_t best = 0;
	const char *end = text + strlen(text);

	measure_text(measure, font_desc, "…", scale, &pixel_w, &pixel_h);
	if (pixel_w > max_pixel_w) {
		return g_strdup("…");
	}

	for (const char *pos = g_utf8_next_char(text); pos <= end;
		 pos = g_utf8_next_char(pos)) {
		int32_t length = (int32_t)(pos - text);
		char *candidate = g_strdup_printf("%.*s…", length, text);
		measure_text(measure, font_desc, candidate, scale, &pixel_w, &pixel_h);
		g_free(candidate);
		if (pixel_w > max_pixel_w) {
			break;
		}
		best = length;
	}

	return g_strdup_printf("%.*s…", best, text);
}

static char *text_ellipsize(struct mango_text_measure *measure,
							const char *font_desc, const char *text,
							float scale, int32_t max_pixel_w) {
	if (!strchr(text, '\n'))
		return text_ellipsize_line(measure, font_desc, text, scale,
								   max_pixel_w);

	GString *result = g_string_new(NULL);
	const char *line = text;

	while (true) {
		const char *newline = strchr(line, '\n');
		size_t length = newline ? (size_t)(newline - line) : strlen(line);
		char *part = g_strndup(line, length);
		int32_t pixel_w = 0, pixel_h = 0;
		measure_text(measure, font_desc, part, scale, &pixel_w, &pixel_h);
		if (pixel_w <= max_pixel_w) {
			g_string_append(result, part);
		} else {
			char *ellipsized = text_ellipsize_line(measure, font_desc, part,
												   scale, max_pixel_w);
			g_string_append(result, ellipsized);
			g_free(ellipsized);
		}
		g_free(part);

		if (!newline)
			break;
		g_string_append_c(result, '\n');
		line = newline + 1;
	}

	return g_string_free(result, false);
}

static cairo_surface_t *
text_surface_create(struct mango_text_measure *measure, const char *font_desc,
					const char *text, float scale, const float color[4],
					int32_t *out_pixel_w, int32_t *out_pixel_h) {
	if (scale <= 0.0f) {
		scale = 1.0f;
	}

	int32_t width = 0, height = 0;
	measure_text(measure, font_desc, text, scale, &width, &height);
	*out_pixel_w = 0;
	*out_pixel_h = 0;
	if (width <= 0 || height <= 0) {
		return NULL;
	}

	cairo_surface_t *surface =
		cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		return NULL;
	}

	cairo_t *cr = cairo_create(surface);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	PangoContext *context = pango_cairo_create_context(cr);
	pango_cairo_context_set_resolution(context, 96.0 * scale);
	PangoLayout *layout = pango_layout_new(context);
	layout_configure(layout, font_desc, text);
	cairo_move_to(cr, 0.0, 0.0);
	cairo_set_source_rgba(cr, color[0], color[1], color[2], color[3]);
	pango_cairo_show_layout(cr, layout);
	cairo_surface_flush(surface);

	g_object_unref(layout);
	g_object_unref(context);
	cairo_destroy(cr);

	*out_pixel_w = width;
	*out_pixel_h = height;
	return surface;
}

static cairo_surface_t *text_surface_create_two_lines(
	struct mango_text_measure *measure, const char *font_desc,
	const char *first, const char *second, float scale, const float color[4],
	int32_t *out_pixel_w, int32_t *out_pixel_h) {
	int32_t first_w, first_h, second_w, second_h;
	cairo_surface_t *first_surface = text_surface_create(
		measure, font_desc, first, scale, color, &first_w, &first_h);
	cairo_surface_t *second_surface = text_surface_create(
		measure, font_desc, second, scale, color, &second_w, &second_h);
	if (!first_surface || !second_surface) {
		if (first_surface)
			cairo_surface_destroy(first_surface);
		if (second_surface)
			cairo_surface_destroy(second_surface);
		return NULL;
	}

	int32_t width = first_w > second_w ? first_w : second_w;
	int32_t height = first_h + second_h;
	cairo_surface_t *surface =
		cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		cairo_surface_destroy(first_surface);
		cairo_surface_destroy(second_surface);
		return NULL;
	}

	cairo_t *cr = cairo_create(surface);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	cairo_set_source_surface(cr, first_surface, 0, 0);
	cairo_paint(cr);
	cairo_set_source_surface(cr, second_surface, (width - second_w) / 2,
							 first_h);
	cairo_paint(cr);
	cairo_surface_flush(surface);

	cairo_destroy(cr);
	cairo_surface_destroy(first_surface);
	cairo_surface_destroy(second_surface);

	*out_pixel_w = width;
	*out_pixel_h = height;
	return surface;
}

static void text_node_install(struct wlr_scene_buffer *scene_buffer,
							  struct mango_text_buffer **slot,
							  cairo_surface_t *surface, int32_t pixel_w,
							  int32_t pixel_h) {
	if (*slot) {
		wlr_buffer_drop(&(*slot)->base);
		*slot = NULL;
	}

	if (!surface) {
		wlr_scene_buffer_set_buffer(scene_buffer, NULL);
		wlr_scene_buffer_set_dest_size(scene_buffer, 0, 0);
		return;
	}

	struct mango_text_buffer *buf = calloc(1, sizeof(*buf));
	if (!buf) {
		cairo_surface_destroy(surface);
		return;
	}
	wlr_buffer_init(&buf->base, &text_buffer_impl, pixel_w, pixel_h);
	buf->surface = surface;
	*slot = buf;

	wlr_scene_buffer_set_buffer(scene_buffer, &buf->base);
}

static void text_node_apply_size(struct wlr_scene_buffer *scene_buffer,
								 int32_t pixel_w, int32_t pixel_h, float scale,
								 int32_t max_logical_w, int32_t max_logical_h,
								 int32_t *out_logical_w,
								 int32_t *out_logical_h) {
	if (scale <= 0.0f) {
		scale = 1.0f;
	}

	int32_t clip_pixel_w = pixel_w;
	int32_t clip_pixel_h = pixel_h;

	if (max_logical_w > 0) {
		int32_t max_pixel_w = (int32_t)(max_logical_w * scale + 0.5f);
		if (max_pixel_w < clip_pixel_w) {
			clip_pixel_w = max_pixel_w;
		}
	}
	if (max_logical_h > 0) {
		int32_t max_pixel_h = (int32_t)(max_logical_h * scale + 0.5f);
		if (max_pixel_h < clip_pixel_h) {
			clip_pixel_h = max_pixel_h;
		}
	}
	if (clip_pixel_w < 0) {
		clip_pixel_w = 0;
	}
	if (clip_pixel_h < 0) {
		clip_pixel_h = 0;
	}

	if (pixel_w > 0 && (clip_pixel_w < pixel_w || clip_pixel_h < pixel_h)) {
		const struct wlr_fbox box = {
			.width = clip_pixel_w,
			.height = clip_pixel_h,
		};
		wlr_scene_buffer_set_source_box(scene_buffer, &box);
	} else {
		wlr_scene_buffer_set_source_box(scene_buffer, NULL);
	}

	int32_t logical_w = (int32_t)(clip_pixel_w / scale + 0.5f);
	int32_t logical_h = (int32_t)(clip_pixel_h / scale + 0.5f);
	wlr_scene_buffer_set_dest_size(scene_buffer, logical_w, logical_h);

	*out_logical_w = logical_w;
	*out_logical_h = logical_h;
}

static void text_node_clear(struct wlr_scene_buffer *scene_buffer,
							struct mango_text_buffer **slot,
							struct wlr_scene_rect *border,
							struct wlr_scene_rect *bg) {
	text_node_install(scene_buffer, slot, NULL, 0, 0);
	wlr_scene_buffer_set_source_box(scene_buffer, NULL);
	wlr_scene_rect_set_size(border, 0, 0);
	wlr_scene_rect_set_size(bg, 0, 0);
#if TEXT_NODE_CORNER_RADIUS
	wlr_scene_rect_set_clipped_region(border, clipped_region_get_default());
#endif
}

MangoJumpLabel *mango_jump_label_node_create(struct wlr_scene_tree *parent,
											 DecorateDrawData data) {
	MangoJumpLabel *node = calloc(1, sizeof(*node));
	if (!node)
		return NULL;

	node->scene = wlr_scene_tree_create(parent);
	if (!node->scene) {
		free(node);
		return NULL;
	}

	node->border = wlr_scene_rect_create(node->scene, 0, 0, (float[4]){0});
	node->bg = wlr_scene_rect_create(node->scene, 0, 0, (float[4]){0});
	node->scene_buffer = wlr_scene_buffer_create(node->scene, NULL);
	if (!node->border || !node->bg || !node->scene_buffer) {
		wlr_scene_node_destroy(&node->scene->node);
		free(node);
		return NULL;
	}

	memcpy(node->fg_color, data.fg_color, sizeof(node->fg_color));
	memcpy(node->bg_color, data.bg_color, sizeof(node->bg_color));
	memcpy(node->focus_fg_color, data.focus_fg_color,
		   sizeof(node->focus_fg_color));
	memcpy(node->focus_bg_color, data.focus_bg_color,
		   sizeof(node->focus_bg_color));
	memcpy(node->border_color, data.border_color, sizeof(node->border_color));
	node->border_width = data.border_width;
	node->corner_radius = data.corner_radius;
	node->padding_x = data.padding_x;
	node->padding_y = data.padding_y;
	node->font_desc =
		g_strdup(data.font_desc ? data.font_desc : "monospace Bold 16");

	node->cached_scale = -1.0f;
	node->scene_buffer->node.data = NULL;
	measure_init(&node->measure);

	return node;
}

void mango_jump_label_node_destroy(MangoJumpLabel *node) {
	if (!node)
		return;

	if (node->buffer) {
		wlr_buffer_drop(&node->buffer->base);
		node->buffer = NULL;
	}
	if (node->scene) {
		wlr_scene_node_destroy(&node->scene->node);
		node->scene = NULL;
	}

	measure_finish(&node->measure);

	g_free(node->font_desc);
	g_free(node->cached_text);
	g_free(node->cached_font_desc);

	free(node);
}

static void jump_label_apply_geometry(MangoJumpLabel *node) {
	float scale = node->cached_scale > 0.0f ? node->cached_scale : 1.0f;

	text_node_apply_size(node->scene_buffer, node->surface_pixel_w,
						 node->surface_pixel_h, scale, 0, 0,
						 &node->text_logical_w, &node->text_logical_h);

	if (node->text_logical_w <= 0 || node->text_logical_h <= 0) {
		wlr_scene_rect_set_size(node->border, 0, 0);
		wlr_scene_rect_set_size(node->bg, 0, 0);
		node->logical_width = 0;
		node->logical_height = 0;
		return;
	}

	int32_t border = node->border_width > 0 ? node->border_width : 0;
	int32_t width = node->text_logical_w + 2 * node->padding_x + 2 * border;
	int32_t height = node->text_logical_h + 2 * node->padding_y + 2 * border;

	node->logical_width = width;
	node->logical_height = height;

	rect_apply_border(node->border, node->border_color, node->corner_radius,
					  node->corner_radius, border, width, height);
	rect_apply(node->bg, node->focused ? node->focus_bg_color : node->bg_color,
			   node->corner_radius, border, border, width - 2 * border,
			   height - 2 * border);

	wlr_scene_node_set_position(&node->scene_buffer->node,
								border + node->padding_x,
								border + node->padding_y);
}

void mango_jump_label_node_update(MangoJumpLabel *node, const char *text,
								  float scale) {
	if (!node || !text)
		return;
	if (scale <= 0.0f) {
		scale = 1.0f;
	}

	const float *fg_color =
		node->focused ? node->focus_fg_color : node->fg_color;

	bool dirty =
		node->cached_scale != scale || !node->cached_text ||
		strcmp(node->cached_text, text) != 0 || !node->cached_font_desc ||
		strcmp(node->cached_font_desc, node->font_desc) != 0 ||
		memcmp(node->cached_fg_color, fg_color, sizeof(node->fg_color)) != 0 ||
		node->cached_focused != node->focused;

	if (dirty) {
		g_free(node->cached_text);
		node->cached_text = g_strdup(text);
		g_free(node->cached_font_desc);
		node->cached_font_desc = g_strdup(node->font_desc);
		node->cached_scale = scale;
		memcpy(node->cached_fg_color, fg_color, sizeof(node->cached_fg_color));
		node->cached_focused = node->focused;

		cairo_surface_t *surface = text_surface_create(
			&node->measure, node->font_desc, text, scale, fg_color,
			&node->surface_pixel_w, &node->surface_pixel_h);
		text_node_install(node->scene_buffer, &node->buffer, surface,
						  node->surface_pixel_w, node->surface_pixel_h);
	}

	jump_label_apply_geometry(node);
}

void mango_jump_label_node_set_focus(MangoJumpLabel *node, bool focused) {
	if (!node || node->focused == focused)
		return;
	node->focused = focused;
	if (node->cached_text) {
		/* update() frees cached_text before copying the new text, so pass
		 * it a copy (local fix: was a use-after-free). */
		char *text = g_strdup(node->cached_text);
		mango_jump_label_node_update(
			node, text, node->cached_scale > 0.0f ? node->cached_scale : 1.0f);
		g_free(text);
	}
}

void mango_jump_label_node_set_background(MangoJumpLabel *node, float r,
										  float g, float b, float a) {
	if (!node)
		return;
	node->bg_color[0] = r;
	node->bg_color[1] = g;
	node->bg_color[2] = b;
	node->bg_color[3] = a;
	if (node->cached_text) {
		mango_jump_label_node_update(
			node, node->cached_text,
			node->cached_scale > 0.0f ? node->cached_scale : 1.0f);
	}
}

void mango_jump_label_node_set_border(MangoJumpLabel *node, float r, float g,
									  float b, float a, int32_t width,
									  int32_t radius) {
	if (!node)
		return;
	node->border_color[0] = r;
	node->border_color[1] = g;
	node->border_color[2] = b;
	node->border_color[3] = a;
	node->border_width = width > 0 ? width : 0;
	node->corner_radius = radius;
	if (node->cached_text) {
		mango_jump_label_node_update(
			node, node->cached_text,
			node->cached_scale > 0.0f ? node->cached_scale : 1.0f);
	}
}

void mango_jump_label_node_set_padding(MangoJumpLabel *node, int32_t pad_x,
									   int32_t pad_y) {
	if (!node)
		return;
	node->padding_x = pad_x >= 0 ? pad_x : 0;
	node->padding_y = pad_y >= 0 ? pad_y : 0;
	if (node->cached_text) {
		mango_jump_label_node_update(
			node, node->cached_text,
			node->cached_scale > 0.0f ? node->cached_scale : 1.0f);
	}
}

MangoBarDecoration *mango_bar_decoration_create(void *cdata, uint32_t type,
												bool is_tab,
												struct wlr_scene_tree *parent,
												DecorateDrawData data,
												int32_t width, int32_t height) {
	MangoBarDecoration *mangobar = calloc(1, sizeof(*mangobar));
	if (!mangobar)
		return NULL;

	mangobar->scene = wlr_scene_tree_create(parent);
	if (!mangobar->scene) {
		free(mangobar);
		return NULL;
	}

	mangobar->border =
		wlr_scene_rect_create(mangobar->scene, 0, 0, (float[4]){0});
	mangobar->bg = wlr_scene_rect_create(mangobar->scene, 0, 0, (float[4]){0});
	mangobar->focus_overlay =
		wlr_scene_rect_create(mangobar->scene, 0, 0, (float[4]){0});
	mangobar->scene_buffer = wlr_scene_buffer_create(mangobar->scene, NULL);
	mangobar->close_buffer = wlr_scene_buffer_create(mangobar->scene, NULL);
	mangobar->min_buffer = wlr_scene_buffer_create(mangobar->scene, NULL);
	mangobar->max_buffer = wlr_scene_buffer_create(mangobar->scene, NULL);
	if (!mangobar->border || !mangobar->bg || !mangobar->focus_overlay ||
		!mangobar->scene_buffer || !mangobar->close_buffer ||
		!mangobar->min_buffer || !mangobar->max_buffer) {
		wlr_scene_node_destroy(&mangobar->scene->node);
		free(mangobar);
		return NULL;
	}
	wlr_scene_node_set_enabled(&mangobar->close_buffer->node, false);
	wlr_scene_node_set_enabled(&mangobar->min_buffer->node, false);
	wlr_scene_node_set_enabled(&mangobar->max_buffer->node, false);
	wlr_scene_node_set_enabled(&mangobar->focus_overlay->node, false);
	mangobar->hover_button = -1;
	mangobar->pressed_button = -1;

	memcpy(mangobar->fg_color, data.fg_color, sizeof(mangobar->fg_color));
	memcpy(mangobar->bg_color, data.bg_color, sizeof(mangobar->bg_color));
	memcpy(mangobar->focus_fg_color, data.focus_fg_color,
		   sizeof(mangobar->focus_fg_color));
	memcpy(mangobar->focus_bg_color, data.focus_bg_color,
		   sizeof(mangobar->focus_bg_color));
	memcpy(mangobar->border_color, data.border_color,
		   sizeof(mangobar->border_color));
	mangobar->border_width = data.border_width;
	mangobar->corner_radius = data.corner_radius;
	mangobar->padding_x = data.padding_x;
	mangobar->padding_y = data.padding_y;
	mangobar->font_desc =
		g_strdup(data.font_desc ? data.font_desc : "monospace Bold 13");

	mangobar->target_width = width;
	mangobar->target_height = height;
	mangobar->type = type;
	mangobar->is_tab = is_tab;
	mangobar->node_data = cdata;

	mangobar->cached_scale = -1.0f;

	mangobar->close_color[0] = 0.68f;
	mangobar->close_color[1] = 0.25f;
	mangobar->close_color[2] = 0.12f;
	mangobar->close_color[3] = 1.0f;
	mangobar->close_hover_color[0] = 0.81f;
	mangobar->close_hover_color[1] = 0.55f;
	mangobar->close_hover_color[2] = 0.47f;
	mangobar->close_hover_color[3] = 1.0f;
	mangobar->close_x_color[0] = mangobar->close_x_color[1] =
		mangobar->close_x_color[2] = mangobar->close_x_color[3] = 1.0f;

	mango_scene_node_set(&mangobar->scene->node, mangobar->type, mangobar);
	measure_init(&mangobar->measure);

	return mangobar;
}

void mango_bar_decoration_destroy(MangoBarDecoration *node) {
	if (!node)
		return;

	if (node->buffer) {
		wlr_buffer_drop(&node->buffer->base);
		node->buffer = NULL;
	}
	if (node->close_texture) {
		wlr_buffer_drop(&node->close_texture->base);
		node->close_texture = NULL;
	}
	if (node->min_texture) {
		wlr_buffer_drop(&node->min_texture->base);
		node->min_texture = NULL;
	}
	if (node->max_texture) {
		wlr_buffer_drop(&node->max_texture->base);
		node->max_texture = NULL;
	}
	if (node->scene) {
		wlr_scene_node_destroy(&node->scene->node);
		node->scene = NULL;
	}

	measure_finish(&node->measure);

	g_free(node->font_desc);
	g_free(node->cached_text);
	g_free(node->cached_font_desc);
	g_free(node->last_text);
	free(node);
}

static float last_scale_or_one(const MangoBarDecoration *node) {
	return node->last_scale > 0.0f ? node->last_scale : 1.0f;
}

static float cached_scale_or_one(const MangoBarDecoration *node) {
	return node->cached_scale > 0.0f ? node->cached_scale : 1.0f;
}

/* ---------------- title bar ---------------- */

/* The bar is laid out `content_height` tall; only `target_height` rows from
 * `clip_top` down are shown. A slide hides the bar's own top rows, a monitor
 * edge hides rows above the output. */
static int32_t titlebar_content_height(const MangoBarDecoration *node) {
	if (node->content_height > 0) {
		return node->content_height;
	}
	return node->target_height > 0 ? node->target_height : 0;
}

static bool titlebar_button_enabled(const MangoBarDecoration *node, int which) {
	if (!node->titlebar) {
		return false;
	}
	if (which == 2) {
		return node->close_enabled;
	}
	return which == 0 || which == 1 ? node->titlebar_minmax : false;
}

static int32_t titlebar_button_size(const MangoBarDecoration *node) {
	int32_t size = node->close_size;
	size = MANGO_MIN(size, titlebar_content_height(node));
	return MANGO_MIN(size, node->target_width);
}

/* Room between two hit circles: a quarter of their size. */
static int32_t titlebar_button_gap(int32_t size) {
	return MANGO_MAX(size / 4, 2);
}

/* Whether a button has room. Leftmost buttons are dropped first when the strip
 * is too narrow, so the close button is kept the longest. */
static bool titlebar_button_fits(const MangoBarDecoration *node, int which) {
	if (!titlebar_button_enabled(node, which)) {
		return false;
	}
	int32_t size = titlebar_button_size(node);
	if (size <= 0) {
		return false;
	}
	int32_t left = node->target_width - node->close_margin - size;
	for (int i = 2; i > which; i--) {
		if (titlebar_button_enabled(node, i)) {
			left -= size + titlebar_button_gap(size);
		}
	}
	return left >= 0;
}

/* which: 0 = minimize, 1 = maximize/restore, 2 = close (right to left). The box
 * is in the full-height layout. */
static bool titlebar_button_box(const MangoBarDecoration *node, int which,
								int32_t *out_x, int32_t *out_y,
								int32_t *out_size) {
	if (!titlebar_button_fits(node, which)) {
		return false;
	}

	int32_t size = titlebar_button_size(node);
	int32_t right = node->target_width - node->close_margin;
	for (int i = 2; i >= 0; i--) {
		if (!titlebar_button_fits(node, i)) {
			continue;
		}
		if (i == which) {
			*out_size = size;
			*out_x = right - size;
			*out_y = (titlebar_content_height(node) - size) / 2;
			return true;
		}
		right -= size + titlebar_button_gap(size);
	}
	return false;
}

/* Width the title may take. It is centred on the strip and has to keep clear
 * of the buttons, so the nearer limit bounds both of its ends. */
static int32_t titlebar_text_width(const MangoBarDecoration *node) {
	int32_t edge = MANGO_MAX(node->padding_x, 8);
	int32_t center = node->target_width / 2;
	int32_t right = node->target_width - edge;

	int32_t x = 0, y = 0, size = 0;
	for (int i = 0; i <= 2; i++) {
		if (titlebar_button_box(node, i, &x, &y, &size)) {
			right = MANGO_MIN(right, x - titlebar_button_gap(size));
		}
	}

	int32_t half = MANGO_MIN(center - edge, right - center);
	return half > 0 ? 2 * half : 0;
}

/* An element of the full-height layout sits at (x, y, w, h) and is drawn from a
 * pixel_w by pixel_h texture. Show only its rows inside the visible strip. */
static void titlebar_clip_buffer(MangoBarDecoration *node,
								 struct wlr_scene_buffer *buffer, int32_t x,
								 int32_t y, int32_t w, int32_t h,
								 int32_t pixel_w, int32_t pixel_h) {
	int32_t y0 = MANGO_MAX(y, node->clip_top);
	int32_t y1 = MANGO_MIN(y + h, node->clip_top + node->target_height);

	if (w <= 0 || h <= 0 || y1 <= y0 || pixel_w <= 0 || pixel_h <= 0) {
		wlr_scene_node_set_enabled(&buffer->node, false);
		return;
	}

	struct wlr_fbox src = buffer->src_box;
	if (wlr_fbox_empty(&src)) {
		src = (struct wlr_fbox){.width = pixel_w, .height = pixel_h};
	}
	src.y += (y0 - y) * src.height / h;
	src.height = (y1 - y0) * src.height / h;

	wlr_scene_buffer_set_source_box(buffer, &src);
	wlr_scene_buffer_set_dest_size(buffer, w, y1 - y0);
	wlr_scene_node_set_position(&buffer->node, x, y0 - node->clip_top);
	wlr_scene_node_set_enabled(&buffer->node, true);
}

static void titlebar_apply_geometry(MangoBarDecoration *node, int32_t width,
									int32_t visible) {
	int32_t content = titlebar_content_height(node);

	if (width <= 0 || visible <= 0 || content <= 0) {
		wlr_scene_node_set_enabled(&node->scene_buffer->node, false);
		wlr_scene_rect_set_size(node->bg, 0, 0);
		wlr_scene_node_set_enabled(&node->focus_overlay->node, false);
		wlr_scene_node_set_enabled(&node->min_buffer->node, false);
		wlr_scene_node_set_enabled(&node->max_buffer->node, false);
		wlr_scene_node_set_enabled(&node->close_buffer->node, false);
		node->text_logical_w = 0;
		node->text_logical_h = 0;
		node->logical_width = 0;
		node->logical_height = 0;
		return;
	}

	/* The tint is one colour, so the strip is drawn as the top of a tint as
	 * tall as the window interior, with the rows below the strip cut out.
	 * Its rounded corners are then the border's inner ones at any strip
	 * height, which a rect only as tall as the strip could not be. */
	bool cut_top = node->clip_top > 0;
	int32_t tint_h =
		cut_top ? visible : MANGO_MAX(visible, node->frame_height);
	int32_t limit = MANGO_MIN(width, tint_h) / 2;
	int32_t left = cut_top ? 0 : MANGO_MIN(node->titlebar_radius_left, limit);
	int32_t right =
		cut_top ? 0 : MANGO_MIN(node->titlebar_radius_right, limit);
	struct fx_corner_radii top = corner_radii_new(left, right, 0, 0);
	struct clipped_region cut = clipped_region_get_default();
	if (!cut_top && tint_h > visible) {
		cut = (struct clipped_region){
			.area = {0, visible, width, tint_h - visible},
			.corners = corner_radii_none(),
		};
	}

	wlr_scene_node_set_enabled(&node->border->node, false);
	rect_apply_radii(node->bg, node->bg_color, top, 0, 0, width, tint_h);
	wlr_scene_rect_set_clipped_region(node->bg, cut);

	if (node->focus_overlay_enabled) {
		rect_apply_radii(node->focus_overlay, node->focus_overlay_color, top, 0,
						 0, width, tint_h);
		wlr_scene_rect_set_clipped_region(node->focus_overlay, cut);
		wlr_scene_node_set_enabled(&node->focus_overlay->node, true);
	} else {
		wlr_scene_node_set_enabled(&node->focus_overlay->node, false);
	}

	int32_t text_w = 0, text_h = 0;
	int32_t avail_w = titlebar_text_width(node);
	if (avail_w > 0) {
		text_node_apply_size(node->scene_buffer, node->surface_pixel_w,
							 node->surface_pixel_h, cached_scale_or_one(node),
							 avail_w, content, &text_w, &text_h);
	}
	node->text_logical_w = text_w;
	node->text_logical_h = text_h;
	titlebar_clip_buffer(node, node->scene_buffer, (width - text_w) / 2,
						 (content - text_h) / 2, text_w, text_h,
						 node->surface_pixel_w, node->surface_pixel_h);

	node->logical_width = width;
	node->logical_height = visible;
}

static int32_t bar_decoration_text_width(MangoBarDecoration *node) {
	if (node->titlebar) {
		return titlebar_text_width(node);
	}
	int32_t border = node->border_width > 0 ? node->border_width : 0;
	int32_t avail = node->target_width - 2 * border - 2 * node->padding_x;
	return avail > 0 ? avail : 0;
}

static int32_t bar_decoration_avail_width(MangoBarDecoration *node) {
	return bar_decoration_text_width(node);
}

static void bar_decoration_apply_geometry(MangoBarDecoration *node) {
	if (node->titlebar) {
		titlebar_apply_geometry(node, node->target_width, node->target_height);
		return;
	}

	int32_t border = node->border_width > 0 ? node->border_width : 0;
	int32_t width = node->target_width > 0 ? node->target_width : 0;
	int32_t height = node->target_height > 0 ? node->target_height : 0;
	int32_t inner_w = width - 2 * border;
	int32_t inner_h = height - 2 * border;
	int32_t avail_w = bar_decoration_avail_width(node);
	int32_t avail_h = inner_h - 2 * node->padding_y;

	if (avail_w <= 0 || avail_h <= 0 || width <= 0 || height <= 0) {
		text_node_clear(node->scene_buffer, &node->buffer, node->border,
						node->bg);
		node->cached_scale = -1.0f;
		node->cached_clip_pixel_w = -1;
		node->text_logical_w = 0;
		node->text_logical_h = 0;
		node->logical_width = 0;
		node->logical_height = 0;
		wlr_scene_node_set_enabled(&node->focus_overlay->node, false);
		return;
	}

	node->logical_width = width;
	node->logical_height = height;
	rect_apply_border(node->border, node->border_color, node->corner_radius,
					  node->corner_radius, border, width, height);
	rect_apply(node->bg, node->focused ? node->focus_bg_color : node->bg_color,
			   node->corner_radius, border, border, inner_w, inner_h);

	float scale = node->cached_scale > 0.0f ? node->cached_scale : 1.0f;
	text_node_apply_size(node->scene_buffer, node->surface_pixel_w,
						 node->surface_pixel_h, scale, 0, avail_h,
						 &node->text_logical_w, &node->text_logical_h);

	int32_t offset_x = (avail_w - node->text_logical_w) / 2;
	int32_t offset_y = (avail_h - node->text_logical_h) / 2;
	if (offset_x < 0) {
		offset_x = 0;
	}
	if (offset_y < 0) {
		offset_y = 0;
	}

	wlr_scene_node_set_position(&node->scene_buffer->node,
								border + node->padding_x + offset_x,
								border + node->padding_y + offset_y);
}

void mango_bar_decoration_set_size(MangoBarDecoration *node, int32_t width,
								   int32_t height) {
	if (!node)
		return;

	if (width < 0)
		width = 0;
	if (height < 0)
		height = 0;

	if (node->target_width == width && node->target_height == height &&
		node->cached_text)
		return;

	node->target_width = width;
	node->target_height = height;

	const char *redraw_text = node->last_text ? node->last_text : "";
	float redraw_scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;

	mango_bar_decoration_update(node, redraw_text, redraw_scale);
}

static void titlebar_buttons_sync(MangoBarDecoration *node);

void mango_bar_decoration_set_view(MangoBarDecoration *node, int32_t width,
									   int32_t visible_height, int32_t clip_top,
									   int32_t content_height,
									   int32_t frame_height, int32_t left_radius,
									   int32_t right_radius) {
	if (!node) {
		return;
	}

	width = GEZERO(width);
	visible_height = GEZERO(visible_height);
	clip_top = GEZERO(clip_top);
	content_height = GEZERO(content_height);
	frame_height = GEZERO(frame_height);
	left_radius = GEZERO(left_radius);
	right_radius = GEZERO(right_radius);

	bool relayout = node->target_width != width ||
					node->content_height != content_height;
	if (!relayout && node->target_height == visible_height &&
		node->clip_top == clip_top && node->frame_height == frame_height &&
		node->titlebar_radius_left == left_radius &&
		node->titlebar_radius_right == right_radius && node->cached_text) {
		return;
	}

	node->target_width = width;
	node->target_height = visible_height;
	node->clip_top = clip_top;
	node->content_height = content_height;
	node->frame_height = frame_height;
	node->titlebar_radius_left = left_radius;
	node->titlebar_radius_right = right_radius;

	/* How much of the strip is showing does not change the layout. */
	if (!node->last_text) {
		return;
	}
	if (relayout || !node->cached_text) {
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
	} else if (node->scene->node.enabled) {
		bar_decoration_apply_geometry(node);
		titlebar_buttons_sync(node);
	}
}

static bool close_button_box(const MangoBarDecoration *node, int32_t *out_x,
							 int32_t *out_y, int32_t *out_size) {
	if (!node->close_enabled || node->close_size <= 0 ||
		node->target_width <= 0 || node->target_height <= 0)
		return false;

	int32_t size = node->close_size;
	if (size > node->target_height)
		size = node->target_height;
	if (size > node->target_width)
		size = node->target_width;
	int32_t margin = node->close_margin;
	if (margin > node->target_width - size)
		margin = node->target_width - size;

	*out_size = size;
	*out_x = node->target_width - size - margin;
	*out_y = (node->target_height - size) / 2;
	return true;
}

static void close_button_render(MangoBarDecoration *node, int32_t size,
								int32_t pixel, float scale, bool hover) {
	cairo_surface_t *surface =
		cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pixel, pixel);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		text_node_install(node->close_buffer, &node->close_texture, NULL, 0, 0);
		return;
	}

	cairo_t *cr = cairo_create(surface);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	double center = pixel / 2.0;
	const float *circle = hover ? node->close_hover_color : node->close_color;
	cairo_set_source_rgba(cr, circle[0], circle[1], circle[2], circle[3]);
	cairo_arc(cr, center, center, center, 0, 2 * 3.14159265358979323846);
	cairo_fill(cr);

	double inset = pixel * 0.30;
	double line_width = pixel * 0.12;
	if (line_width < 1.0)
		line_width = 1.0;
	cairo_set_line_width(cr, line_width);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_source_rgba(cr, node->close_x_color[0], node->close_x_color[1],
						  node->close_x_color[2], node->close_x_color[3]);
	cairo_move_to(cr, inset, inset);
	cairo_line_to(cr, pixel - inset, pixel - inset);
	cairo_move_to(cr, pixel - inset, inset);
	cairo_line_to(cr, inset, pixel - inset);
	cairo_stroke(cr);

	cairo_surface_flush(surface);
	cairo_destroy(cr);

	text_node_install(node->close_buffer, &node->close_texture, surface, pixel,
					  pixel);

	node->close_cached_size = size;
	node->close_cached_scale = scale;
	node->close_cached_hover = hover;
	node->close_cached_valid = true;
}

static void titlebar_rounded_square(cairo_t *cr, double x0, double y0,
									double x1, double y1, double r) {
	cairo_new_sub_path(cr);
	cairo_arc(cr, x1 - r, y0 + r, r, -0.5 * 3.14159265358979323846, 0);
	cairo_arc(cr, x1 - r, y1 - r, r, 0, 0.5 * 3.14159265358979323846);
	cairo_arc(cr, x0 + r, y1 - r, r, 0.5 * 3.14159265358979323846,
			  3.14159265358979323846);
	cairo_arc(cr, x0 + r, y0 + r, r, 3.14159265358979323846,
			  1.5 * 3.14159265358979323846);
	cairo_close_path(cr);
}

/* A line-art glyph, about 14 px in a 24 px hit circle: a bar, a square (two
 * overlapped when maximized) and an x, in the title colour. Returns the
 * texture, or NULL. */
static cairo_surface_t *titlebar_button_render(MangoBarDecoration *node,
											   int which, int32_t pixel,
											   bool hover, bool pressed) {
	cairo_surface_t *surface =
		cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pixel, pixel);
	if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
		cairo_surface_destroy(surface);
		return NULL;
	}

	cairo_t *cr = cairo_create(surface);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	/* Hover: a circle in the title colour at 15 %, urgent_color on close.
	 * A press makes it a little stronger. */
	double center = pixel / 2.0;
	if (hover || pressed) {
		float circle[4];
		if (which == 2) {
			memcpy(circle, node->close_color, sizeof(circle));
		} else {
			memcpy(circle, node->fg_color, sizeof(circle));
			circle[3] *= pressed ? 0.26f : 0.15f;
		}
		cairo_set_source_rgba(cr, circle[0], circle[1], circle[2], circle[3]);
		cairo_arc(cr, center, center, center - 0.5, 0,
				  2 * 3.14159265358979323846);
		cairo_fill(cr);
		if (pressed && which == 2) {
			cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.15);
			cairo_fill(cr);
		}
	}

	float fg[4];
	memcpy(fg, node->fg_color, sizeof(fg));
	if (!node->focused) {
		fg[3] *= 0.6f;
	}
	cairo_set_source_rgba(cr, fg[0], fg[1], fg[2], fg[3]);

	double line = pixel * 0.065;
	if (line < 1.0) {
		line = 1.0;
	}
	cairo_set_line_width(cr, line);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

	double lo = pixel * 0.21, hi = pixel * 0.79, mid = pixel * 0.5;
	double r = pixel * 0.06;

	switch (which) {
	case 2:
		/* close */
		cairo_move_to(cr, lo, lo);
		cairo_line_to(cr, hi, hi);
		cairo_move_to(cr, hi, lo);
		cairo_line_to(cr, lo, hi);
		cairo_stroke(cr);
		break;
	case 0:
		/* minimize */
		cairo_move_to(cr, lo, mid);
		cairo_line_to(cr, hi, mid);
		cairo_stroke(cr);
		break;
	case 1:
		if (node->maximized) {
			/* restore: a square in front of the top and right edges of
			 * another */
			double a = pixel * 0.44, b = pixel * 0.56;
			cairo_move_to(cr, a, lo);
			cairo_line_to(cr, hi - r, lo);
			cairo_arc(cr, hi - r, lo + r, r, -0.5 * 3.14159265358979323846, 0);
			cairo_line_to(cr, hi, b - r);
			cairo_arc(cr, hi - r, b - r, r, 0, 0.5 * 3.14159265358979323846);
			cairo_line_to(cr, b, b);
			cairo_stroke(cr);
			titlebar_rounded_square(cr, lo, a, b, hi, r);
		} else {
			titlebar_rounded_square(cr, lo, lo, hi, hi, r);
		}
		cairo_stroke(cr);
		break;
	}

	cairo_surface_flush(surface);
	cairo_destroy(cr);
	return surface;
}

static struct wlr_scene_buffer *
titlebar_button_buffer(const MangoBarDecoration *node, int which) {
	return which == 0   ? node->min_buffer
		   : which == 1 ? node->max_buffer
						: node->close_buffer;
}

static struct mango_text_buffer **
titlebar_button_texture(MangoBarDecoration *node, int which) {
	return which == 0   ? &node->min_texture
		   : which == 1 ? &node->max_texture
						: &node->close_texture;
}

static void titlebar_button_sync(MangoBarDecoration *node, int which) {
	struct wlr_scene_buffer *buffer = titlebar_button_buffer(node, which);
	struct mango_text_buffer **texture = titlebar_button_texture(node, which);

	int32_t x = 0, y = 0, size = 0;
	if (!titlebar_button_box(node, which, &x, &y, &size)) {
		text_node_install(buffer, texture, NULL, 0, 0);
		node->titlebar_cached_valid[which] = false;
		wlr_scene_node_set_enabled(&buffer->node, false);
		return;
	}

	float scale = last_scale_or_one(node);
	int32_t pixel = (int32_t)(size * scale + 0.5f);
	if (pixel < 1) {
		pixel = 1;
	}

	bool hover = node->hover_button == which;
	bool pressed = node->pressed_button == which;
	if (!node->titlebar_cached_valid[which] ||
		node->titlebar_cached_size != pixel ||
		node->titlebar_cached_scale != scale ||
		node->titlebar_cached_focused != node->focused ||
		node->titlebar_cached_maximized != node->maximized ||
		node->titlebar_cached_hover[which] != hover ||
		node->titlebar_cached_pressed[which] != pressed ||
		memcmp(node->titlebar_cached_fg, node->fg_color,
			   sizeof(node->fg_color)) != 0) {
		cairo_surface_t *surface =
			titlebar_button_render(node, which, pixel, hover, pressed);
		text_node_install(buffer, texture, surface, pixel, pixel);
		node->titlebar_cached_valid[which] = true;
		node->titlebar_cached_hover[which] = hover;
		node->titlebar_cached_pressed[which] = pressed;
	}

	/* The crop is relative to the whole texture, so drop the previous one. */
	wlr_scene_buffer_set_source_box(buffer, NULL);
	titlebar_clip_buffer(node, buffer, x, y, size, size, pixel, pixel);
	wlr_scene_node_place_above(&buffer->node, &node->scene_buffer->node);
}

static void titlebar_buttons_sync(MangoBarDecoration *node) {
	titlebar_button_sync(node, 0);
	titlebar_button_sync(node, 1);
	titlebar_button_sync(node, 2);

	int32_t size = titlebar_button_size(node);
	node->titlebar_cached_size = (int32_t)(size * last_scale_or_one(node) + 0.5f);
	node->titlebar_cached_scale = last_scale_or_one(node);
	node->titlebar_cached_focused = node->focused;
	node->titlebar_cached_maximized = node->maximized;
	memcpy(node->titlebar_cached_fg, node->fg_color,
		   sizeof(node->titlebar_cached_fg));
}


static void close_button_sync(MangoBarDecoration *node) {
	if (!node || !node->close_buffer)
		return;

	if (node->titlebar) {
		titlebar_buttons_sync(node);
		return;
	}

	int32_t x = 0, y = 0, size = 0;
	if (!close_button_box(node, &x, &y, &size)) {
		text_node_install(node->close_buffer, &node->close_texture, NULL, 0, 0);
		node->close_cached_valid = false;
		wlr_scene_node_set_enabled(&node->close_buffer->node, false);
		return;
	}

	float scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;
	int32_t pixel = (int32_t)(size * scale + 0.5f);
	if (pixel < 1)
		pixel = 1;

	if (!node->close_cached_valid || node->close_cached_size != size ||
		node->close_cached_scale != scale ||
		node->close_cached_hover != node->close_hover) {
		close_button_render(node, size, pixel, scale, node->close_hover);
	}

	wlr_scene_buffer_set_dest_size(node->close_buffer, size, size);
	wlr_scene_node_set_position(&node->close_buffer->node, x, y);
	wlr_scene_node_place_above(&node->close_buffer->node,
							   &node->scene_buffer->node);
	wlr_scene_node_set_enabled(&node->close_buffer->node, true);
}

void mango_bar_decoration_update(MangoBarDecoration *node, const char *text,
								 float scale) {
	if (!node || !text)
		return;
	if (scale <= 0.0f) {
		scale = 1.0f;
	}

	if (!node->last_text || strcmp(node->last_text, text) != 0) {
		g_free(node->last_text);
		node->last_text = g_strdup(text);
	}
	node->last_scale = scale;

	/*
	 * Keep the pending text current while hidden, but do not rasterize it.
	 * Invalidating cached_text makes the next visible set_size/update render
	 * with the final target geometry instead of a zero-width hidden layout.
	 */
	if (!node->scene->node.enabled) {
		g_free(node->cached_text);
		node->cached_text = NULL;
		node->cached_scale = -1.0f;
		return;
	}

	float titlebar_fg[4];
	const float *fg_color;
	if (node->titlebar) {
		memcpy(titlebar_fg, node->fg_color, sizeof(titlebar_fg));
		if (!node->focused)
			titlebar_fg[3] *= 0.6f;
		fg_color = titlebar_fg;
	} else {
		fg_color = node->focused ? node->focus_fg_color : node->fg_color;
	}

	int32_t avail_w = bar_decoration_avail_width(node);
	int32_t avail_pixel_w = (int32_t)(avail_w * scale + 0.5f);

	int32_t natural_pixel_w = 0, natural_pixel_h = 0;
	measure_text(&node->measure, node->font_desc, text, scale, &natural_pixel_w,
				 &natural_pixel_h);

	bool overlong = avail_pixel_w > 0 && natural_pixel_w > avail_pixel_w;
	int32_t clip_pixel_w = overlong ? avail_pixel_w : 0;

	bool dirty =
		node->cached_scale != scale || !node->cached_text ||
		strcmp(node->cached_text, text) != 0 || !node->cached_font_desc ||
		strcmp(node->cached_font_desc, node->font_desc) != 0 ||
		memcmp(node->cached_fg_color, fg_color, sizeof(node->fg_color)) != 0 ||
		node->cached_focused != node->focused ||
		node->cached_center_secondary_line != node->center_secondary_line ||
		node->cached_clip_pixel_w != clip_pixel_w;

	if (dirty) {
		char *ellipsized = NULL;
		const char *display = text;
		if (overlong) {
			ellipsized = text_ellipsize(&node->measure, node->font_desc, text,
										scale, avail_pixel_w);
			display = ellipsized;
		}

		g_free(node->cached_text);
		node->cached_text = g_strdup(text);
		g_free(node->cached_font_desc);
		node->cached_font_desc = g_strdup(node->font_desc);
		node->cached_scale = scale;
		memcpy(node->cached_fg_color, fg_color, sizeof(node->cached_fg_color));
		node->cached_focused = node->focused;
		node->cached_center_secondary_line = node->center_secondary_line;
		node->cached_clip_pixel_w = clip_pixel_w;

		cairo_surface_t *surface = NULL;
		const char *second_line =
			node->center_secondary_line ? strchr(display, '\n') : NULL;
		if (second_line) {
			char *first = g_strndup(display, second_line - display);
			surface = text_surface_create_two_lines(
				&node->measure, node->font_desc, first, second_line + 1, scale,
				fg_color, &node->surface_pixel_w, &node->surface_pixel_h);
			g_free(first);
		} else {
			surface = text_surface_create(
				&node->measure, node->font_desc, display, scale, fg_color,
				&node->surface_pixel_w, &node->surface_pixel_h);
		}
		text_node_install(node->scene_buffer, &node->buffer, surface,
						  node->surface_pixel_w, node->surface_pixel_h);
		g_free(ellipsized);
	}

	bar_decoration_apply_geometry(node);
	close_button_sync(node);
}

void mango_bar_decoration_set_focus(MangoBarDecoration *node, bool focused) {
	if (!node || node->focused == focused)
		return;
	node->focused = focused;
	if (node->last_text) {
		float scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;
		mango_bar_decoration_update(node, node->last_text, scale);
	}
}

void mango_bar_decoration_set_center_secondary_line(MangoBarDecoration *node,
													bool centered) {
	if (!node || node->center_secondary_line == centered)
		return;

	node->center_secondary_line = centered;
	if (node->last_text) {
		float scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;
		mango_bar_decoration_update(node, node->last_text, scale);
	}
}

void mango_bar_decoration_set_colors(MangoBarDecoration *node,
									 const float fg[4], const float bg[4]) {
	if (!node)
		return;

	memcpy(node->fg_color, fg, sizeof(node->fg_color));
	memcpy(node->bg_color, bg, sizeof(node->bg_color));

	if (node->last_text) {
		float scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;
		mango_bar_decoration_update(node, node->last_text, scale);
	}
}

void mango_bar_decoration_set_close(MangoBarDecoration *node, bool enabled,
										int32_t size, int32_t margin) {
	if (!node) {
		return;
	}

	if (node->close_enabled == enabled && node->close_size == size &&
		node->close_margin == margin) {
		return;
	}

	node->close_enabled = enabled;
	node->close_size = size;
	node->close_margin = margin;
	/* In a title bar the buttons bound the title. */
	if (node->titlebar && node->last_text) {
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
		return;
	}
	close_button_sync(node);
}

void mango_bar_decoration_set_close_color(MangoBarDecoration *node,
										  const float circle[4]) {
	if (!node || !circle)
		return;

	memcpy(node->close_color, circle, sizeof(node->close_color));
	for (int i = 0; i < 3; i++)
		node->close_hover_color[i] = circle[i] + (1.0f - circle[i]) * 0.4f;
	node->close_hover_color[3] = circle[3];

	node->close_cached_valid = false;
	for (int i = 0; i < 3; i++)
		node->titlebar_cached_valid[i] = false;
	close_button_sync(node);
}

void mango_bar_decoration_set_close_hover(MangoBarDecoration *node,
										  bool hover) {
	if (!node || node->close_hover == hover)
		return;
	node->close_hover = hover;
	close_button_sync(node);
}

bool mango_bar_decoration_close_contains(MangoBarDecoration *node, double lx,
										 double ly) {
	if (!node)
		return false;

	if (node->titlebar)
		return mango_bar_decoration_button_at(node, lx, ly) == 2;

	int32_t x = 0, y = 0, size = 0;
	if (!close_button_box(node, &x, &y, &size))
		return false;

	return lx >= x && lx < x + size && ly >= y && ly < y + size;
}

int32_t mango_bar_decoration_button_at(MangoBarDecoration *node, double lx,
									   double ly) {
	if (!node || !node->titlebar) {
		return -1;
	}

	/* Boxes are in the full-height layout. */
	ly += node->clip_top;
	for (int i = 0; i <= 2; i++) {
		int32_t x = 0, y = 0, size = 0;
		if (!titlebar_button_box(node, i, &x, &y, &size)) {
			continue;
		}
		if (lx >= x && lx < x + size && ly >= y && ly < y + size) {
			return i;
		}
	}
	return -1;
}

void mango_bar_decoration_set_titlebar(MangoBarDecoration *node, bool titlebar) {
	if (!node || node->titlebar == titlebar) {
		return;
	}

	node->titlebar = titlebar;
	if (!titlebar) {
		return;
	}

	/* The two styles do not share a text or button texture. */
	node->cached_scale = -1.0f;
	for (int i = 0; i < 3; i++) {
		node->titlebar_cached_valid[i] = false;
	}
	if (node->last_text) {
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
	}
}

void mango_bar_decoration_set_tint(MangoBarDecoration *node,
								   const float color[4]) {
	if (!node || !color)
		return;
	memcpy(node->bg_color, color, sizeof(node->bg_color));
	if (node->last_text)
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
}

void mango_bar_decoration_set_title_font(MangoBarDecoration *node,
										 const char *font_desc) {
	if (!node || !font_desc)
		return;
	if (node->font_desc && strcmp(node->font_desc, font_desc) == 0)
		return;
	g_free(node->font_desc);
	node->font_desc = g_strdup(font_desc);
	if (node->last_text)
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
}

void mango_bar_decoration_set_minmax(MangoBarDecoration *node, bool enabled) {
	if (!node || node->titlebar_minmax == enabled) {
		return;
	}
	node->titlebar_minmax = enabled;
	/* In a title bar the buttons bound the title. */
	if (node->last_text) {
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
		return;
	}
	close_button_sync(node);
}

void mango_bar_decoration_set_hover_button(MangoBarDecoration *node,
										   int32_t button) {
	if (!node || node->hover_button == button)
		return;
	node->hover_button = button;
	node->close_hover = button == 2;
	close_button_sync(node);
}

void mango_bar_decoration_set_pressed_button(MangoBarDecoration *node,
											 int32_t button) {
	if (!node || node->pressed_button == button)
		return;
	node->pressed_button = button;
	close_button_sync(node);
}

void mango_bar_decoration_set_maximized(MangoBarDecoration *node,
										bool maximized) {
	if (!node || node->maximized == maximized)
		return;
	node->maximized = maximized;
	close_button_sync(node);
}

void mango_bar_decoration_set_focus_overlay(MangoBarDecoration *node,
											bool enabled,
											const float color[4]) {
	if (!node)
		return;
	bool changed = node->focus_overlay_enabled != enabled;
	if (color) {
		changed = changed ||
				  memcmp(node->focus_overlay_color, color, sizeof(float[4])) !=
					  0;
		memcpy(node->focus_overlay_color, color,
			   sizeof(node->focus_overlay_color));
	}
	node->focus_overlay_enabled = enabled;
	if (changed && node->last_text)
		mango_bar_decoration_update(node, node->last_text,
									last_scale_or_one(node));
}

void mango_jump_label_node_apply_config(MangoJumpLabel *node,
										const DecorateDrawData *data) {
	if (!node || !data)
		return;

	memcpy(node->fg_color, data->fg_color, sizeof(node->fg_color));
	memcpy(node->bg_color, data->bg_color, sizeof(node->bg_color));
	memcpy(node->focus_fg_color, data->focus_fg_color,
		   sizeof(node->focus_fg_color));
	memcpy(node->focus_bg_color, data->focus_bg_color,
		   sizeof(node->focus_bg_color));
	memcpy(node->border_color, data->border_color, sizeof(node->border_color));
	node->border_width = data->border_width;
	node->corner_radius = data->corner_radius;
	node->padding_x = data->padding_x;
	node->padding_y = data->padding_y;

	g_free(node->font_desc);
	node->font_desc =
		g_strdup(data->font_desc ? data->font_desc : "monospace Bold 16");

	if (node->cached_text) {
		mango_jump_label_node_update(
			node, node->cached_text,
			node->cached_scale > 0.0f ? node->cached_scale : 1.0f);
	}
}

void mango_bar_decoration_apply_config(MangoBarDecoration *node,
									   const DecorateDrawData *data) {
	if (!node || !data)
		return;

	memcpy(node->fg_color, data->fg_color, sizeof(node->fg_color));
	memcpy(node->bg_color, data->bg_color, sizeof(node->bg_color));
	memcpy(node->focus_fg_color, data->focus_fg_color,
		   sizeof(node->focus_fg_color));
	memcpy(node->focus_bg_color, data->focus_bg_color,
		   sizeof(node->focus_bg_color));
	memcpy(node->border_color, data->border_color, sizeof(node->border_color));
	node->border_width = data->border_width;
	node->corner_radius = data->corner_radius;
	node->padding_x = data->padding_x;
	node->padding_y = data->padding_y;

	g_free(node->font_desc);
	node->font_desc =
		g_strdup(data->font_desc ? data->font_desc : "monospace Bold 13");

	if (node->last_text) {
		float scale = node->last_scale > 0.0f ? node->last_scale : 1.0f;
		mango_bar_decoration_update(node, node->last_text, scale);
	}
}
