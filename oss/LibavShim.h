// B54: the only C surface Reelhouse's Swift code sees. FFmpeg's own structs never cross it.
// LGPL-2.1-or-later, like the FFmpeg code it is linked with inside Libav.framework.
#ifndef LIBAV_SHIM_H
#define LIBAV_SHIM_H
#include <stdint.h>

typedef struct ls_decoder ls_decoder;
enum { LS_CODEC_TRUEHD = 1, LS_CODEC_DTS = 2, LS_CODEC_MP2 = 3 };
enum { LS_OK = 0, LS_ERR_ALLOC = -1, LS_ERR_OPEN = -2, LS_ERR_DECODE = -3,
       LS_ERR_CAPACITY = -4, LS_ERR_FORMAT = -5,
       LS_ERR_ARG = -6,
       LS_ERR_IO = -7,            // the reader's read callback failed
       LS_ERR_UNRECOGNISED = -8,  // bytes do not match the requested container kind
       LS_ERR_MALFORMED = -9,    // container structure FFmpeg could not parse
       LS_ERR_FILTER = -10 };    // the deinterlacing filter failed (graph build, push or pull); decoder errors keep LS_ERR_DECODE

// Video decoding (planar 4:2:0 at 8, 10 or 12 bits; 10-bit 4:4:4 too). Frame times are the caller's own packet timestamps.
#define LS_NOPTS INT64_MIN
enum { LS_VCODEC_MPEG4 = 1, LS_VCODEC_MPEG2 = 2, LS_VCODEC_MSMPEG4V3 = 3,
       LS_VCODEC_AV1 = 4,    // decoded by dav1d (film grain applied by the decoder)
       LS_VCODEC_VP9 = 5,
       LS_VCODEC_MPEG1 = 6,
       LS_VCODEC_H264 = 7,      // software H.264, for interlaced files the hardware decoder refuses
       LS_VCODEC_HEVC = 8 };    // software HEVC, for 12-bit 4:2:0 files the hardware decoder refuses
enum { LS_EOF = 2, LS_AGAIN = 3 };         // alongside LS_OK = 0; errors stay negative
typedef struct ls_video ls_video;
typedef struct {
  const uint8_t *plane[3]; int linesize[3];  // Y, U, V; valid until the next ls_video_* call
  int width, height;
  int64_t pts, duration;                     // caller's units, as sent; pts is LS_NOPTS if unknown, duration is 0 if unknown
  int key_frame, interlaced, top_field_first;
  // 1 when this picture came out of the deinterlacing filter (it is then progressive: interlaced = 0,
  // duration = 0 (unknown), no mastering / light-level data). 0 for every picture that went straight through.
  int deinterlaced;
  int color_matrix, color_primaries, color_transfer, full_range;  // raw AVCOL_* values
  int sar_num, sar_den;                      // 0/1 if unknown
  // 8, 10 or 12. Ten- and twelve-bit planes hold 16-bit little-endian samples in the low 10 or 12 bits; linesize stays in bytes.
  int bit_depth;
  // 1 for planar 4:4:4 (U and V are full size); 0 for 4:2:0. Only 10-bit 4:4:4 is produced.
  int chroma_444;
  // Mastering display colour volume, in HDR10 SEI units: chromaticities in 0.00002, luminance in 0.0001 cd/m2.
  // Primaries are in FFmpeg / Matroska order: red, green, blue (not the SEI's green, blue, red).
  int has_mastering;
  uint16_t display_primaries[3][2];          // [R,G,B][x,y]
  uint16_t white_point[2];                   // x, y
  uint32_t max_luminance, min_luminance;
  int has_light_level;
  uint16_t max_cll, max_fall;                // cd/m2
} ls_frame;
// codec_tag is the container tag (AVI FourCC; 0 = unknown): FFmpeg picks codec-specific behaviour from it (e.g. the Xvid IDCT).
// threads <= 0 means "auto". extradata may be NULL. Returns NULL on failure.
ls_video *ls_video_open(int codec, uint32_t codec_tag, int width, int height,
                        const uint8_t *extradata, int extradata_size, int threads);
// data == NULL starts draining. Returns LS_OK, LS_AGAIN, or a negative LS_ERR_*.
// LS_AGAIN: the decoder's input queue is full and the packet was NOT taken; call ls_video_receive
// until it returns LS_OK (needs more input), then send the same packet again.
// After ls_video_send(NULL) the decoder accepts no packets until ls_video_flush.
int ls_video_send(ls_video *v, const uint8_t *data, int size,
                  int64_t pts, int64_t dts, int64_t duration, int key);
// 1 = frame written to *out; LS_OK (0) = needs more input; LS_EOF = drained; negative = error.
int ls_video_receive(ls_video *v, ls_frame *out);
void ls_video_flush(ls_video *v);
void ls_video_close(ls_video *v);
// 1 if this build contains the decoder, else 0.
int ls_video_available(int codec);
// Deinterlacing (bwdif, mode=send_field: one picture per field, so one packet may yield two pictures or none;
// keep calling ls_video_receive until it returns LS_OK). 1 if this build has the filter.
int ls_video_deinterlace_available(void);
// Turn it on or off; call before the first ls_video_send. LS_OK, or LS_ERR_ARG for a NULL decoder or when
// `on` is set and this build has no filter. With it on, frames pass straight through (deinterlaced = 0, no
// filter, no copy) until the first frame flagged interlaced; from then on every 4:2:0 frame (8 or 10 bit) goes through
// the filter, including after ls_video_flush. Frames in any other format pass straight through. Filtered
// pictures carry floor(filter pts / 2) (LS_NOPTS stays LS_NOPTS) and duration 0. The caller's time unit must
// therefore be fine enough that half a coded frame step is at least 1 unit (the engine sends nanoseconds): in
// coarse units both fields of a frame would get the same pts. A change of picture size, format or sample aspect
// drains the old filter (its pictures come out first) and builds a new one.
// TEST-ONLY: on == 2 enables it but makes every graph build fail, so the next interlaced frame makes
// ls_video_receive return LS_ERR_FILTER. Never passed by production code.
int ls_video_set_deinterlace(ls_video *v, int on);

// ---- Container reading (AVI, MOV/MP4, MPEG-TS, MPEG-PS). Timestamps are in the stream's own time base. ----
typedef struct ls_reader ls_reader;
// Fill `buf` with up to `size` bytes from absolute `offset`. Return bytes read, 0 at end, negative on error.
typedef int (*ls_read_fn)(void *opaque, int64_t offset, uint8_t *buf, int size);
enum { LS_STREAM_OTHER = 0, LS_STREAM_VIDEO = 1, LS_STREAM_AUDIO = 2, LS_STREAM_SUBTITLE = 3 };
enum { LS_CONTAINER_AVI = 1, LS_CONTAINER_MOV = 2, LS_CONTAINER_MPEGTS = 3, LS_CONTAINER_MPEGPS = 4 };
typedef struct {
  int kind;
  int video_codec;            // LS_VCODEC_* or 0 when this build has no decoder for it
  char codec_name[32];        // FFmpeg's short name, e.g. "mpeg4", "mp3", "ac3"
  int width, height;
  int sample_rate, channels;
  uint32_t codec_tag;         // container FourCC, 0 if unknown
  int time_base_num, time_base_den;
  int64_t duration;           // in time-base units, LS_NOPTS if unknown
  const uint8_t *extradata; int extradata_size;   // owned by the reader
  int color_primaries, color_transfer, color_matrix, full_range;   // raw AVCOL_* values; 2/2/2/0 when unspecified
  int attached_pic;           // 1 for cover art (AV_DISPOSITION_ATTACHED_PIC)
  int has_dovi;               // 1 when the stream carries a Dolby Vision configuration record
  const uint8_t *dovi_record; int dovi_record_size;  // the dvcC/dvvC payload (24 bytes); owned by the reader
  int64_t start_time;         // time-base units, LS_NOPTS if unknown
  char language[8];           // the stream's `language` metadata, "" if none
  int rotation;               // display rotation in degrees clockwise: 0, 90, 180 or 270 (AV_PKT_DATA_DISPLAYMATRIX); 0 when absent
  // Mastering display (AV_PKT_DATA_MASTERING_DISPLAY_METADATA in the stream's coded side data), as real numbers:
  // R, G, B x/y (0...1), white point x/y, then max and min luminance in cd/m2. Zeroed when has_mastering is 0.
  int has_mastering;
  double mastering[10];
  int max_cll, max_fall;      // AV_PKT_DATA_CONTENT_LIGHT_LEVEL, cd/m2; 0 when absent
  int program_id;             // id of the first AVProgram listing this stream, -1 when there is none
  int block_align;            // codecpar block_align (ADPCM block size, PCM frame size), 0 if unknown
  int bits_per_coded_sample;  // codecpar bits_per_coded_sample (ADPCM: 4 for IMA/MS), 0 if unknown
  int64_t bit_rate;           // codecpar bit_rate in bits/s (WMA derives its coding parameters from it; an unset rate opens with FFmpeg's 200000 default), 0 if unknown
} ls_stream;
typedef struct {
  int stream; const uint8_t *data; int size;      // valid until the next ls_reader_* call
  int64_t pts, dts, duration; int key;            // pts/dts LS_NOPTS if unknown; duration 0 if unknown
  const uint8_t *new_extradata; int new_extradata_size;   // AV_PKT_DATA_NEW_EXTRADATA on this packet (NULL / 0 if none); valid until the next ls_reader_* call
  int discard;                                    // AV_PKT_FLAG_DISCARD: decode it, but do not show it (an edit list starts mid-GOP)
} ls_packet;
// total_size < 0 means unknown. `container` is an LS_CONTAINER_* kind: the leading bytes must match it (LS_ERR_UNRECOGNISED
// otherwise) and its demuxer is forced. For MPEG-TS and MPEG-PS the probe is capped at 4 MiB of data and 5 s of analysis. On failure returns NULL and sets *err to
// LS_ERR_IO, LS_ERR_UNRECOGNISED, LS_ERR_MALFORMED or LS_ERR_ALLOC.
ls_reader *ls_reader_open(void *opaque, ls_read_fn read, int64_t total_size, int container, int *err);
int ls_reader_stream_count(ls_reader *r);
// Streams can appear after open (TS adds them mid-file); has_dovi is 0 for any stream added after open.
int ls_reader_stream(ls_reader *r, int index, ls_stream *out);
// 1 = packet written to *out; LS_EOF = end; LS_ERR_IO if the read callback failed; else LS_ERR_MALFORMED.
int ls_reader_next(ls_reader *r, ls_packet *out);
int ls_reader_seek(ls_reader *r, int stream, int64_t timestamp);  // to the keyframe at or before; before the first keyframe, to the first one
// Byte-position seek (`avformat_seek_file` with AVSEEK_FLAG_BYTE): reading resumes at `pos` (clamped to the data); the
// demuxer resyncs on its own (MPEG-TS on the next sync byte). LS_ERR_ARG for pos < 0; LS_ERR_IO if a read failed.
int ls_reader_seek_byte(ls_reader *r, int64_t pos);
void ls_reader_close(ls_reader *r);

ls_decoder *ls_open(int codec, int sample_rate, int channels);
// Open a decoder by FFmpeg name (PCM, ADPCM, Vorbis, WMA...). Sets sample_rate, a default channel layout, block_align,
// bits_per_coded_sample and bit_rate (0 = unset; WMA derives its coding parameters from it, and an unset rate opens with FFmpeg's 200000 default) before opening, and copies extradata into a padded buffer. NULL when this build has no
// such decoder or it fails to open. ls_decode then also accepts U8 (16-bit out) and DBL (24-bit out) samples.
ls_decoder *ls_open_named(const char *name, int sample_rate, int channels, int block_align,
                          int bits_per_coded_sample, int64_t bit_rate, const uint8_t *extradata, int extradata_size);
// `out` must hold out_capacity_frames * 8 int32 samples: frames wider than 8 channels are
// rejected with LS_ERR_FORMAT before anything is written.
int ls_decode(ls_decoder *d, const uint8_t *data, int size,
              int32_t *out, int out_capacity_frames,
              int *out_frames, int *out_channels, uint64_t *out_layout_mask, int *out_bits);
void ls_reset(ls_decoder *d);
void ls_close(ls_decoder *d);
const char *ls_version(void);

// ---- Image subtitles (PGS, VobSub): decoded to palette bitmaps; the caller draws them. ----
typedef struct ls_sub ls_sub;
enum { LS_SCODEC_PGS = 1, LS_SCODEC_DVDSUB = 2 };
typedef struct {
  int x, y, w, h;               // canvas coordinates
  const uint8_t *indices; int linesize;   // w x h 8-bit palette indices; valid until the next ls_sub_* call
  // RGBA, straight alpha, R in the LOW byte (word = A<<24 | B<<16 | G<<8 | R). Converted from FFmpeg's 0xAARRGGBB palette words.
  uint32_t palette[256];
  int palette_count;            // capped at 256
  int forced;                   // AV_SUBTITLE_FLAG_FORCED
} ls_sub_rect;
typedef struct {
  int64_t pts;                  // caller's units, as sent
  uint32_t start_display_ms, end_display_ms;  // decoder offsets; end == UINT32_MAX or 0 when unknown
  int canvas_width, canvas_height;            // 0 when the decoder does not know
  int rect_count;               // 0 = a clear
} ls_sub_set;
// extradata may be NULL (VobSub then guesses a palette). NULL on failure or when this build lacks the decoder.
ls_sub *ls_sub_open(int codec, const uint8_t *extradata, int extradata_size);
// 1 = a set was produced (read rects with ls_sub_rect_at); 0 = nothing yet; negative LS_ERR_*.
// Rects with w*h > 4096*2304 or w <= 0 or h <= 0 are skipped (not an error).
int ls_sub_decode(ls_sub *s, const uint8_t *data, int size, int64_t pts, ls_sub_set *out);
int ls_sub_rect_at(ls_sub *s, int index, ls_sub_rect *out);   // LS_OK or LS_ERR_ARG
void ls_sub_flush(ls_sub *s);
void ls_sub_close(ls_sub *s);
int ls_sub_available(int codec);
#endif
