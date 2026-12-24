#include "LibASSShim.h"
#include "LibASSBudget.h"
#include <ass/ass.h>
#include <arm_neon.h>
#include <hb.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct rs_ctx {
    ass_budget budget;
    ASS_Library *lib;
    ASS_Renderer *renderer;
    ASS_Track *track;
    ASS_Image *images;
    rs_frame frame;
    // What a new renderer is given after rs_clear_caches.
    char *family;
    int32_t glyph_max, bitmap_mb, frame_w, frame_h, storage_w, storage_h;
    double pixel_aspect, line_position;
    int has_colour, redraw;   // redraw: the next picture is new although libass may see no change
    float colour[12];
};

static void quiet(int level, const char *fmt, va_list args, void *data) { (void)level; (void)fmt; (void)args; (void)data; }

const char *rs_version(void) { return LIBASS_VERSION == 0x01705000 ? "0.17.5" : "unexpected"; }

// The tables of a font that takes HarfBuzz through all the code it has for finding a glyph's size by drawing it, which
// it does when FreeType refuses a glyph. Glyph 0 is a COLR glyph: glyph 0's outline in one colour. Glyph 1 isn't, so it
// is drawn plainly, by way of VARC (composite glyphs; this table has none).
static hb_blob_t *warm_table(hb_face_t *face, hb_tag_t tag, void *data) {
    (void)face; (void)data;
    static const char colr[] = {0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,   // version 1, no version 0 glyphs or layers
                                0, 0, 0, 34, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,   // where the glyph list is
                                0, 0, 0, 1, 0, 0, 0, 0, 0, 10,   // one glyph, 0; its paint follows
                                10, 0, 0, 6, 0, 0, 2, 0, 0, 0x40, 0};   // PaintGlyph 0, then PaintSolid
    static const char varc[24] = {0, 1};
    if (tag == HB_TAG('C', 'O', 'L', 'R')) return hb_blob_create(colr, sizeof colr, HB_MEMORY_MODE_READONLY, NULL, NULL);
    if (tag == HB_TAG('V', 'A', 'R', 'C')) return hb_blob_create(varc, sizeof varc, HB_MEMORY_MODE_READONLY, NULL, NULL);
    return NULL;
}

// HarfBuzz makes some objects once for the whole process, and if there is no memory at that moment it keeps an empty
// one for good. So those libass can reach (listed in BUILD.md) are made here, outside any context's budget.
static void warm_harfbuzz(void) {
    hb_unicode_funcs_get_default();
    hb_language_get_default();
    hb_shape_list_shapers();
    hb_face_t *face = hb_face_create_for_tables(warm_table, NULL, NULL);
    hb_font_t *font = hb_font_create(face);   // the default font functions
    hb_glyph_extents_t extents;
    hb_font_get_glyph_extents(font, 0, &extents);
    hb_font_get_glyph_extents(font, 1, &extents);
    hb_font_destroy(font);
    hb_face_destroy(face);
}

// Everything libass made is gone with the budget's blocks.
static void forget(rs_ctx *c) {
    c->lib = NULL;
    c->renderer = NULL;
    c->track = NULL;
    c->images = NULL;
    memset(&c->frame, 0, sizeof c->frame);
}

// Every libass call goes through here. If memory runs out inside `work`, the context is failed and empty, and this is 0.
#define WITHIN(c, work) (ASS_WITHIN(&(c)->budget, work) ? 1 : (forget(c), 0))

int32_t rs_failed(rs_ctx *c) { return !c || c->budget.failed; }

rs_ctx *rs_open(void) {
    static pthread_once_t warm = PTHREAD_ONCE_INIT;
    pthread_once(&warm, warm_harfbuzz);
    rs_ctx *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (!WITHIN(c, c->lib = ass_library_init()) || !c->lib) { free(c); return NULL; }
    ass_set_message_cb(c->lib, quiet, NULL);   // libass's messages can carry font names and text
    ass_set_extract_fonts(c->lib, 1);
    return c;
}

static void close_all(rs_ctx *c) {
    if (c->track) ass_free_track(c->track);
    if (c->renderer) ass_renderer_done(c->renderer);
    if (c->lib) ass_library_done(c->lib);
}

void rs_close(rs_ctx *c) {
    if (!c) return;
    if (!rs_failed(c)) {
        WITHIN(c, close_all(c));
#ifdef ASS_BUDGET_FAULTS
        if (ass_budget_libass_blocks(&c->budget)) { fputs("libass leaked\n", stderr); abort(); }
#endif
        // What is left is FreeType's: its hvf driver doesn't free the variation data of a system font.
        ass_budget_give_up(&c->budget);
    }
    free(c->family);
    free(c);
}

int32_t rs_add_font(rs_ctx *c, const char *name, const uint8_t *data, int32_t size) {
    if (rs_failed(c) || !name || !data || size <= 0) return 0;
    return WITHIN(c, ass_add_font(c->lib, name, (const char *)data, size));
}

static void make_renderer(rs_ctx *c) {
    c->renderer = ass_renderer_init(c->lib);
    if (!c->renderer) return;
    ass_set_cache_limits(c->renderer, c->glyph_max, c->bitmap_mb);
    ass_set_hinting(c->renderer, ASS_HINTING_NONE);
    ass_set_fonts(c->renderer, NULL, c->family, ASS_FONTPROVIDER_CORETEXT, NULL, 1);
    ass_set_frame_size(c->renderer, c->frame_w, c->frame_h);
    ass_set_storage_size(c->renderer, c->storage_w, c->storage_h);
    ass_set_pixel_aspect(c->renderer, c->pixel_aspect);
    ass_set_line_position(c->renderer, c->line_position);
}

int32_t rs_start(rs_ctx *c, const char *family, int32_t glyph_max, int32_t bitmap_mb) {
    if (rs_failed(c) || c->renderer) return 0;
    free(c->family);
    c->family = family ? strdup(family) : NULL;
    c->glyph_max = glyph_max;
    c->bitmap_mb = bitmap_mb;
    return WITHIN(c, make_renderer(c)) && c->renderer;
}

static void drop_track(rs_ctx *c) {
    if (c->track) ass_free_track(c->track);
    c->track = NULL;
    c->redraw = 1;
}

static void read_script(rs_ctx *c, const uint8_t *data, int32_t size) {
    drop_track(c);
    // Without a codepage libass parses its own copy and never writes to ours.
    c->track = ass_read_memory(c->lib, (char *)data, (size_t)size, NULL);
}

int32_t rs_load_script(rs_ctx *c, const uint8_t *data, int32_t size) {
    if (rs_failed(c) || !data || size <= 0) return 0;
    return WITHIN(c, read_script(c, data, size)) && c->track;
}

static void read_header(rs_ctx *c, const uint8_t *data, int32_t size) {
    drop_track(c);
    c->track = ass_new_track(c->lib);
    if (c->track) ass_process_codec_private(c->track, (const char *)data, size);
}

int32_t rs_load_header(rs_ctx *c, const uint8_t *data, int32_t size) {
    if (rs_failed(c) || !data || size <= 0) return 0;
    return WITHIN(c, read_header(c, data, size)) && c->track;
}

void rs_add_event(rs_ctx *c, const uint8_t *data, int32_t size, int64_t start, int64_t duration) {
    if (!c || !c->track || !data || size <= 0) return;
    WITHIN(c, ass_process_chunk(c->track, (const char *)data, size, start, duration));
}

int32_t rs_event_count(rs_ctx *c) { return c && c->track ? c->track->n_events : 0; }

#define MAX_SIDE 8192
static int sized(const rs_ctx *c) { return c->frame_w >= 1 && c->frame_w <= MAX_SIDE && c->frame_h >= 1 && c->frame_h <= MAX_SIDE; }

void rs_set_size(rs_ctx *c, int32_t fw, int32_t fh, int32_t sw, int32_t sh, double par) {
    if (!c || !c->renderer) return;
    if (fw < 1 || fw > MAX_SIDE || fh < 1 || fh > MAX_SIDE) {
        c->frame_w = c->frame_h = 0;   // nothing is drawn until a good size arrives
        c->images = NULL;
        memset(&c->frame, 0, sizeof c->frame);
        return;
    }
    c->frame_w = fw; c->frame_h = fh; c->storage_w = sw; c->storage_h = sh; c->pixel_aspect = par;
    WITHIN(c, {
        ass_set_frame_size(c->renderer, fw, fh);
        ass_set_storage_size(c->renderer, sw, sh);
        ass_set_pixel_aspect(c->renderer, par);
    });
}

void rs_set_line_position(rs_ctx *c, double percent) {
    if (!c || !c->renderer) return;
    c->line_position = percent;
    WITHIN(c, ass_set_line_position(c->renderer, percent));
}

static int64_t area(rs_rect r) { return (int64_t)r.w * r.h; }
static rs_rect joined(rs_rect a, rs_rect b) {
    int32_t x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    int32_t r = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w, d = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (rs_rect){x, y, r - x, d - y};
}
static int touches(rs_rect a, rs_rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

// The part of an image inside the frame, in 64 bits: a hostile script can place one near INT32_MAX.
static int clipped(const ASS_Image *i, rs_rect bounds, rs_rect *out) {
    int64_t left = i->dst_x > bounds.x ? i->dst_x : bounds.x, top = i->dst_y > bounds.y ? i->dst_y : bounds.y;
    int64_t right = (int64_t)i->dst_x + i->w, bottom = (int64_t)i->dst_y + i->h;
    if (right > (int64_t)bounds.x + bounds.w) right = (int64_t)bounds.x + bounds.w;
    if (bottom > (int64_t)bounds.y + bounds.h) bottom = (int64_t)bounds.y + bounds.h;
    if (i->w <= 0 || i->h <= 0 || right <= left || bottom <= top) return 0;
    *out = (rs_rect){(int32_t)left, (int32_t)top, (int32_t)(right - left), (int32_t)(bottom - top)};
    return 1;
}

// Regions never overlap, so their stacking order cannot matter.
static void add_region(rs_frame *f, rs_rect r) {
    for (int i = 0; i < f->region_count;) {
        rs_rect j = joined(f->regions[i], r);
        if (touches(f->regions[i], r) || area(j) <= (area(f->regions[i]) + area(r)) * 3 / 2) {
            r = j;
            f->regions[i] = f->regions[--f->region_count];
            i = 0;
        } else i++;
    }
    if (f->region_count == RS_MAX_REGIONS) {
        int best = 0; int64_t cost = INT64_MAX;
        for (int i = 0; i < f->region_count; i++) {
            int64_t grown = area(joined(f->regions[i], r)) - area(f->regions[i]);
            if (grown < cost) { cost = grown; best = i; }
        }
        r = joined(f->regions[best], r);
        f->regions[best] = f->regions[--f->region_count];
        add_region(f, r);
        return;
    }
    f->regions[f->region_count++] = r;
}

int32_t rs_render(rs_ctx *c, int64_t now, rs_frame *out) {
    if (rs_failed(c)) return -1;
    if (!c->renderer || !c->track || !out || !sized(c)) return 0;
    int change = 0;
    if (!WITHIN(c, c->images = ass_render_frame(c->renderer, c->track, now, &change))) return -1;
    memset(&c->frame, 0, sizeof c->frame);
    c->frame.change = c->redraw ? 2 : change;
    c->redraw = 0;
    for (ASS_Image *i = c->images; i; i = i->next) {
        rs_rect r;
        if (!clipped(i, (rs_rect){0, 0, c->frame_w, c->frame_h}, &r)) continue;
        c->frame.image_count++;
        c->frame.mask_pixels += area(r);
        add_region(&c->frame, r);
    }
    *out = c->frame;
    return 1;
}

static inline uint8x8_t div255(uint16x8_t v) { return vrshrn_n_u16(vrsraq_n_u16(v, v, 8), 8); }
static inline uint8_t div255s(uint32_t v) { v += 128; return (uint8_t)((v + (v >> 8)) >> 8); }

static void blend_row(uint8_t *dst, const uint8_t *mask, int32_t n, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint8x8_t vr = vdup_n_u8(r), vg = vdup_n_u8(g), vb = vdup_n_u8(b), va = vdup_n_u8(a);
    int32_t x = 0;
    for (; x + 8 <= n; x += 8) {
        uint8x8_t m = vld1_u8(mask + x);
        if (vget_lane_u64(vreinterpret_u64_u8(m), 0) == 0) continue;
        uint8x8_t k = div255(vmull_u8(m, va)), inv = vmvn_u8(k);
        uint8x8x4_t d = vld4_u8(dst + 4 * x);
        d.val[0] = div255(vmlal_u8(vmull_u8(d.val[0], inv), vb, k));
        d.val[1] = div255(vmlal_u8(vmull_u8(d.val[1], inv), vg, k));
        d.val[2] = div255(vmlal_u8(vmull_u8(d.val[2], inv), vr, k));
        d.val[3] = vqadd_u8(k, div255(vmull_u8(d.val[3], inv)));
        vst4_u8(dst + 4 * x, d);
    }
    for (; x < n; x++) {
        uint32_t k = div255s((uint32_t)mask[x] * a), inv = 255 - k;
        uint8_t *p = dst + 4 * x;
        p[0] = div255s(p[0] * inv + b * k);
        p[1] = div255s(p[1] * inv + g * k);
        p[2] = div255s(p[2] * inv + r * k);
        uint32_t alpha = k + div255s(p[3] * inv);
        p[3] = (uint8_t)(alpha > 255 ? 255 : alpha);
    }
}

static uint8_t transformed(const float *row, float r, float g, float b) {
    float v = row[0] * r + row[1] * g + row[2] * b + row[3];
    return (uint8_t)((v > 0 ? v < 1 ? v : 1 : 0) * 255 + 0.5f);   // NaN lands on 0
}

void rs_blend(rs_ctx *c, int32_t index, uint8_t *bgra, int64_t stride) {
    if (!c || !bgra || index < 0 || index >= c->frame.region_count) return;
    rs_rect g = c->frame.regions[index];
    for (ASS_Image *i = c->images; i; i = i->next) {
        // Clipped to the region, which is all the caller's buffer holds.
        rs_rect r;
        if (!clipped(i, g, &r)) continue;
        uint8_t a = (uint8_t)(255 - (i->color & 0xFF));
        if (!a) continue;
        uint8_t red = (uint8_t)(i->color >> 24), green = (uint8_t)(i->color >> 16), blue = (uint8_t)(i->color >> 8);
        if (c->has_colour) {
            float r = red / 255.0f, gr = green / 255.0f, b = blue / 255.0f;
            red = transformed(c->colour, r, gr, b);
            green = transformed(c->colour + 4, r, gr, b);
            blue = transformed(c->colour + 8, r, gr, b);
        }
        for (int32_t y = r.y; y < r.y + r.h; y++)
            blend_row(bgra + (int64_t)(y - g.y) * stride + (int64_t)(r.x - g.x) * 4,
                      i->bitmap + ((int64_t)y - i->dst_y) * i->stride + ((int64_t)r.x - i->dst_x), r.w,
                      red, green, blue, a);
    }
}

int32_t rs_ycbcr_matrix(rs_ctx *c) { return c && c->track ? (int32_t)c->track->YCbCrMatrix : YCBCR_UNKNOWN; }

void rs_set_colour_transform(rs_ctx *c, const float *m12) {
    if (!c) return;
    int has = m12 != NULL;
    if (has == c->has_colour && (!has || !memcmp(c->colour, m12, sizeof c->colour))) return;
    c->has_colour = has;
    if (has) memcpy(c->colour, m12, sizeof c->colour);
    c->redraw = 1;
}

int64_t rs_active_end(rs_ctx *c, int64_t now) {
    int64_t latest = -1;
    if (!c || !c->track) return latest;
    for (int i = 0; i < c->track->n_events; i++) {
        const ASS_Event *e = &c->track->events[i];
        if (e->Duration <= 0 || now < e->Start) continue;
        int64_t end;
        if (__builtin_add_overflow((int64_t)e->Start, (int64_t)e->Duration, &end)) end = INT64_MAX;
        if (now < end && end > latest) latest = end;
    }
    return latest;
}

int32_t rs_style_count(rs_ctx *c) { return c && c->track ? c->track->n_styles : 0; }

// libass can't empty its caches on request (lower limits only bite at the next render, and the font caches have none),
// so the renderer is replaced: that frees every cache and the last picture.
static void replace_renderer(rs_ctx *c) {
    ass_renderer_done(c->renderer);
    // Where the old renderer had placed each line: a new one could take it for its own.
    for (int i = 0; c->track && i < c->track->n_events; i++) {
        ass_free(c->track->events[i].render_priv);   // libass's, and counted in its budget
        c->track->events[i].render_priv = NULL;
    }
    make_renderer(c);
}

void rs_clear_caches(rs_ctx *c) {
    if (!c || !c->renderer) return;
    c->images = NULL;
    memset(&c->frame, 0, sizeof c->frame);
    c->redraw = 1;
    WITHIN(c, replace_renderer(c));
}
