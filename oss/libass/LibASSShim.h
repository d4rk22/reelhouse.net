// Small C API over libass: everything Reelhouse needs, nothing else is exported (`_rs_*`).
// One `rs_ctx` belongs to one thread at a time.
//
// If a call would take libass and its libraries over the memory budget (below), it returns failure, the context lets go
// of everything it held, and from then on every call on it does nothing and returns failure; rs_close still ends it.
#ifndef LIBASS_SHIM_H
#define LIBASS_SHIM_H
#include <stdint.h>

typedef struct rs_ctx rs_ctx;

#define RS_MAX_REGIONS 6
typedef struct { int32_t x, y, w, h; } rs_rect;
typedef struct {
    int32_t change;        // 0 same as the last call, 1 moved, 2 content changed (always after a load, transform change or cache clear)
    int32_t image_count;   // libass bitmaps in this picture
    int64_t mask_pixels;   // total bitmap area: what blending costs
    int32_t region_count;
    rs_rect regions[RS_MAX_REGIONS];
} rs_frame;

const char *rs_version(void);
rs_ctx *rs_open(void);
void rs_close(rs_ctx *ctx);
/// Whether the context ran out of memory (or is NULL). It never recovers: open another.
int32_t rs_failed(rs_ctx *ctx);
/// Before `rs_start`. The bytes are copied by libass. 1 on success; a font libass can't read is skipped by `rs_start`.
int32_t rs_add_font(rs_ctx *ctx, const char *name, const uint8_t *data, int32_t size);
/// Makes the renderer. 1 on success.
int32_t rs_start(rs_ctx *ctx, const char *default_family, int32_t glyph_max, int32_t bitmap_cache_mb);
/// A whole script (sidecar), or a track header followed by `rs_add_event`. 1 on success.
int32_t rs_load_script(rs_ctx *ctx, const uint8_t *data, int32_t size);
int32_t rs_load_header(rs_ctx *ctx, const uint8_t *data, int32_t size);
/// Check `rs_failed` after a batch.
void rs_add_event(rs_ctx *ctx, const uint8_t *data, int32_t size, int64_t start_ms, int64_t duration_ms);
int32_t rs_event_count(rs_ctx *ctx);
/// A frame side outside 1...8192 is refused: rs_render returns 0 until a good size is set.
void rs_set_size(rs_ctx *ctx, int32_t frame_w, int32_t frame_h, int32_t storage_w, int32_t storage_h, double pixel_aspect);
/// 0 = at the bottom, 100 = at the top; moves only lines without an exact position.
void rs_set_line_position(rs_ctx *ctx, double percent);
/// Lays the picture for `now_ms` out and splits it into regions. 1 on success, 0 when there is nothing to draw
/// with (no start, script or size), -1 when the context is failed.
int32_t rs_render(rs_ctx *ctx, int64_t now_ms, rs_frame *out);
/// Blends region `index` of the last rendered picture into a cleared premultiplied BGRA buffer of that region's size.
void rs_blend(rs_ctx *ctx, int32_t index, uint8_t *bgra, int64_t stride);
/// The script's `YCbCr Matrix` as libass's ASS_YCbCrMatrix value: 0 missing, 1 unreadable, 2 None, 3 BT.601 TV, ...
/// 1 without a track.
int32_t rs_ycbcr_matrix(rs_ctx *ctx);
/// Row-major 3x4 applied to each image's RGB (0-1) before blending, never to its alpha; NULL = as written.
void rs_set_colour_transform(rs_ctx *ctx, const float *m12);
/// Latest end (ms) of the events active at now_ms; -1 when none.
int64_t rs_active_end(rs_ctx *ctx, int64_t now_ms);
/// Includes the "Default" style libass gives every track. 0 without a track.
int32_t rs_style_count(rs_ctx *ctx);
/// Frees everything cached, including the last picture. Limits and settings stay; render again before blending.
void rs_clear_caches(rs_ctx *ctx);

/// Bytes libass, FreeType, HarfBuzz and FriBidi hold now, in all contexts together. HarfBuzz keeps a little for the
/// whole process, and what a failed context had in it.
int64_t rs_memory_used(void);
/// What libass, FreeType and FriBidi may hold (LibASSBudget.c); 0 or less restores the default, 256 MB. HarfBuzz has
/// 64 MB of its own on top, whatever this is.
void rs_set_memory_budget(int64_t bytes);
#endif
