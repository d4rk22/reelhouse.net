// B54 shim. LGPL-2.1-or-later. See LibavShim.h.
#include "LibavShim.h"
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/display.h>
#include <libavutil/pixdesc.h>
#include <libavutil/version.h>
#include <libavutil/opt.h>
#include <libavutil/bprint.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <stdio.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

struct ls_decoder {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
};

// FFmpeg's log level is a process-wide global that decoder threads read: set it once, before any
// codec or demuxer is opened, so it is never written while they run and logging never depends
// on which entry point was called first.
static pthread_once_t log_once = PTHREAD_ONCE_INIT;
static void quiet_logs(void) { av_log_set_level(AV_LOG_QUIET); }

const char *ls_version(void) { return av_version_info(); }

ls_decoder *ls_open(int codec, int sample_rate, int channels) {
    pthread_once(&log_once, quiet_logs);
    enum AVCodecID id = codec == LS_CODEC_TRUEHD ? AV_CODEC_ID_TRUEHD
                      : codec == LS_CODEC_DTS ? AV_CODEC_ID_DTS
                      : codec == LS_CODEC_MP2 ? AV_CODEC_ID_MP2 : AV_CODEC_ID_NONE;
    const AVCodec *c = avcodec_find_decoder(id);
    if (!c) return NULL;
    ls_decoder *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->ctx = avcodec_alloc_context3(c);
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (!d->ctx || !d->pkt || !d->frame) { ls_close(d); return NULL; }
    d->ctx->sample_rate = sample_rate;
    if (channels > 0) av_channel_layout_default(&d->ctx->ch_layout, channels);
    if (avcodec_open2(d->ctx, c, NULL) < 0) { ls_close(d); return NULL; }
    return d;
}

ls_decoder *ls_open_named(const char *name, int sample_rate, int channels, int block_align,
                          int bits_per_coded_sample, int64_t bit_rate, const uint8_t *extradata, int extradata_size) {
    pthread_once(&log_once, quiet_logs);
    if (!name) return NULL;
    const AVCodec *c = avcodec_find_decoder_by_name(name);
    if (!c) return NULL;
    ls_decoder *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->ctx = avcodec_alloc_context3(c);
    d->pkt = av_packet_alloc();
    d->frame = av_frame_alloc();
    if (!d->ctx || !d->pkt || !d->frame) { ls_close(d); return NULL; }
    d->ctx->sample_rate = sample_rate;
    if (channels > 0) av_channel_layout_default(&d->ctx->ch_layout, channels);
    d->ctx->block_align = block_align;
    d->ctx->bits_per_coded_sample = bits_per_coded_sample;
    if (bit_rate > 0) d->ctx->bit_rate = bit_rate;
    if (extradata && extradata_size > 0) {
        d->ctx->extradata = av_mallocz((size_t)extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!d->ctx->extradata) { ls_close(d); return NULL; }
        memcpy(d->ctx->extradata, extradata, (size_t)extradata_size);
        d->ctx->extradata_size = extradata_size;
    }
    if (avcodec_open2(d->ctx, c, NULL) < 0) { ls_close(d); return NULL; }
    return d;
}

void ls_reset(ls_decoder *d) { if (d && d->ctx) avcodec_flush_buffers(d->ctx); }

void ls_close(ls_decoder *d) {
    if (!d) return;
    avcodec_free_context(&d->ctx);
    av_packet_free(&d->pkt);
    av_frame_free(&d->frame);
    free(d);
}

// Right-justified, sign-extended integer at `bits`. Integer formats keep the decoder's own
// depth; float (lossy DTS core) becomes 24-bit with clamping.
static int32_t sample_at(const AVFrame *f, int ch, int i, int bits) {
    int channels = f->ch_layout.nb_channels;
    switch (f->format) {
    case AV_SAMPLE_FMT_S16:  return ((const int16_t *)f->data[0])[i * channels + ch];
    case AV_SAMPLE_FMT_S16P: return ((const int16_t *)f->data[ch])[i];
    case AV_SAMPLE_FMT_S32:  return ((const int32_t *)f->data[0])[i * channels + ch] >> (32 - bits);
    case AV_SAMPLE_FMT_S32P: return ((const int32_t *)f->data[ch])[i] >> (32 - bits);
    case AV_SAMPLE_FMT_FLT:
    case AV_SAMPLE_FMT_FLTP: {
        float x = f->format == AV_SAMPLE_FMT_FLT ? ((const float *)f->data[0])[i * channels + ch]
                                                 : ((const float *)f->data[ch])[i];
        long v = lrintf(x * 8388608.0f);
        return (int32_t)(v > 8388607 ? 8388607 : v < -8388608 ? -8388608 : v);
    }
    case AV_SAMPLE_FMT_U8:   return (((const uint8_t *)f->data[0])[i * channels + ch] - 128) << 8;
    case AV_SAMPLE_FMT_U8P:  return (((const uint8_t *)f->data[ch])[i] - 128) << 8;
    case AV_SAMPLE_FMT_DBL:
    case AV_SAMPLE_FMT_DBLP: {
        double x = f->format == AV_SAMPLE_FMT_DBL ? ((const double *)f->data[0])[i * channels + ch]
                                                  : ((const double *)f->data[ch])[i];
        long v = lrint(x * 8388608.0);
        return (int32_t)(v > 8388607 ? 8388607 : v < -8388608 ? -8388608 : v);
    }
    default: return 0;
    }
}

static int bits_for(const AVCodecContext *ctx, int format) {
    if (format == AV_SAMPLE_FMT_S16 || format == AV_SAMPLE_FMT_S16P) return 16;
    if (format == AV_SAMPLE_FMT_U8 || format == AV_SAMPLE_FMT_U8P) return 16;
    if (format == AV_SAMPLE_FMT_FLT || format == AV_SAMPLE_FMT_FLTP) return 24;
    if (format == AV_SAMPLE_FMT_DBL || format == AV_SAMPLE_FMT_DBLP) return 24;
    return ctx->bits_per_raw_sample == 16 ? 16 : 24;
}

int ls_decode(ls_decoder *d, const uint8_t *data, int size,
              int32_t *out, int out_capacity_frames,
              int *out_frames, int *out_channels, uint64_t *out_layout_mask, int *out_bits) {
    if (!d || !out_frames || !out_channels || !out_layout_mask || !out_bits) return LS_ERR_ARG;
    *out_frames = 0; *out_channels = 0; *out_layout_mask = 0; *out_bits = 0;
    d->pkt->data = (uint8_t *)data;
    d->pkt->size = size;
    if (avcodec_send_packet(d->ctx, d->pkt) < 0) return LS_ERR_DECODE;
    for (;;) {
        int r = avcodec_receive_frame(d->ctx, d->frame);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
        if (r < 0) return LS_ERR_DECODE;
        AVFrame *f = d->frame;
        int fmt = f->format;
        if (fmt != AV_SAMPLE_FMT_S16 && fmt != AV_SAMPLE_FMT_S16P && fmt != AV_SAMPLE_FMT_S32 &&
            fmt != AV_SAMPLE_FMT_S32P && fmt != AV_SAMPLE_FMT_FLT && fmt != AV_SAMPLE_FMT_FLTP &&
            fmt != AV_SAMPLE_FMT_U8 && fmt != AV_SAMPLE_FMT_U8P && fmt != AV_SAMPLE_FMT_DBL && fmt != AV_SAMPLE_FMT_DBLP) {
            av_frame_unref(f);
            return LS_ERR_FORMAT;
        }
        int channels = f->ch_layout.nb_channels;
        // The capacity argument counts FRAMES and the caller sizes `out` for at most 8 channels
        // per frame (LibavDecoder: capacityFrames * 8 Int32s). Refuse anything wider BEFORE any
        // write, so a stream that decodes to more channels cannot run past the buffer.
        if (channels < 1 || channels > 8) { av_frame_unref(f); return LS_ERR_FORMAT; }
        int bits = bits_for(d->ctx, fmt);
        if (*out_frames + f->nb_samples > out_capacity_frames) { av_frame_unref(f); return LS_ERR_CAPACITY; }
        for (int i = 0; i < f->nb_samples; i++)
            for (int ch = 0; ch < channels; ch++)
                out[(*out_frames + i) * channels + ch] = sample_at(f, ch, i, bits);
        *out_frames += f->nb_samples;
        *out_channels = channels;
        *out_bits = bits;
        *out_layout_mask = f->ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? f->ch_layout.u.mask : 0;
        av_frame_unref(f);
    }
    return LS_OK;
}

// ---- Video decoding ----

struct ls_video {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;
    // Deinterlacing (bwdif). The graph exists only once an interlaced 4:2:0 (8 or 10-bit) frame has been seen.
    int deint;                  // requested by ls_video_set_deinterlace
    int seen_interlaced;        // latched by the first interlaced frame; survives ls_video_flush
    int graph_eos_sent;         // end-of-stream has been sent to the graph (once)
    AVFilterGraph *graph;
    AVFilterContext *src, *sink;
    int graph_w, graph_h, graph_fmt, graph_sar_num, graph_sar_den;
    AVFrame *held;              // a frame waiting for the old graph to drain before a rebuild
    AVFrame *fframe;            // the filtered picture handed out by ls_video_receive
};

static enum AVCodecID video_codec_id(int codec) {
    switch (codec) {
    case LS_VCODEC_MPEG4: return AV_CODEC_ID_MPEG4;
    case LS_VCODEC_MPEG1: return AV_CODEC_ID_MPEG1VIDEO;
    case LS_VCODEC_MPEG2: return AV_CODEC_ID_MPEG2VIDEO;
    case LS_VCODEC_MSMPEG4V3: return AV_CODEC_ID_MSMPEG4V3;
    case LS_VCODEC_AV1: return AV_CODEC_ID_AV1;
    case LS_VCODEC_VP9: return AV_CODEC_ID_VP9;
    case LS_VCODEC_H264: return AV_CODEC_ID_H264;
    case LS_VCODEC_HEVC: return AV_CODEC_ID_HEVC;
    default: return AV_CODEC_ID_NONE;
    }
}

// AV1 is decoded by dav1d, selected by name (FFmpeg's own native AV1 decoder is hardware-only and is not built).
static const AVCodec *video_decoder(int codec) {
    enum AVCodecID id = video_codec_id(codec);
    if (id == AV_CODEC_ID_NONE) return NULL;
    if (id == AV_CODEC_ID_AV1) return avcodec_find_decoder_by_name("libdav1d");
    return avcodec_find_decoder(id);
}

int ls_video_available(int codec) {
    return video_decoder(codec) != NULL;
}

// Rounded value * scale, clamped to [0, max].
static uint32_t scaled(AVRational q, double scale, double max) {
    if (q.den == 0) return 0;
    double v = av_q2d(q) * scale + 0.5;
    return v < 0 ? 0 : v > max ? (uint32_t)max : (uint32_t)v;
}

static void free_graph(ls_video *v) {
    avfilter_graph_free(&v->graph);   // frees the filters too
    v->src = v->sink = NULL;
    v->graph_eos_sent = 0;
}

void ls_video_close(ls_video *v) {
    if (!v) return;
    free_graph(v);
    av_frame_free(&v->fframe);
    av_frame_free(&v->held);
    avcodec_free_context(&v->ctx);
    av_packet_free(&v->pkt);
    av_frame_free(&v->frame);
    free(v);
}

ls_video *ls_video_open(int codec, uint32_t codec_tag, int width, int height,
                        const uint8_t *extradata, int extradata_size, int threads) {
    pthread_once(&log_once, quiet_logs);
    const AVCodec *c = video_decoder(codec);
    if (!c) return NULL;
    ls_video *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    v->ctx = avcodec_alloc_context3(c);
    v->pkt = av_packet_alloc();
    v->frame = av_frame_alloc();
    v->fframe = av_frame_alloc();
    v->held = av_frame_alloc();
    if (!v->ctx || !v->pkt || !v->frame || !v->fframe || !v->held) { ls_video_close(v); return NULL; }
    v->ctx->codec_tag = codec_tag;
    v->ctx->width = width;
    v->ctx->height = height;
    if (extradata && extradata_size > 0) {
        v->ctx->extradata = av_mallocz(extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!v->ctx->extradata) { ls_video_close(v); return NULL; }
        memcpy(v->ctx->extradata, extradata, extradata_size);
        v->ctx->extradata_size = extradata_size;
    }
    v->ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    v->ctx->thread_count = threads > 0 ? threads : 0;
    if (avcodec_open2(v->ctx, c, NULL) < 0) { ls_video_close(v); return NULL; }
    return v;
}

int ls_video_send(ls_video *v, const uint8_t *data, int size,
                  int64_t pts, int64_t dts, int64_t duration, int key) {
    if (!v) return LS_ERR_ARG;
    if (!data) {
        int r = avcodec_send_packet(v->ctx, NULL);
        if (r == AVERROR(EAGAIN)) return LS_AGAIN;
        return (r < 0 && r != AVERROR_EOF) ? LS_ERR_DECODE : LS_OK;
    }
    if (size <= 0) return LS_ERR_ARG;
    // Copy into a padded packet: video decoders may read past the end of the caller's buffer.
    AVPacket *pkt = v->pkt;
    if (av_new_packet(pkt, size) < 0) return LS_ERR_ALLOC;
    memcpy(pkt->data, data, size);
    pkt->pts = pts == LS_NOPTS ? AV_NOPTS_VALUE : pts;
    pkt->dts = dts == LS_NOPTS ? AV_NOPTS_VALUE : dts;
    pkt->duration = duration;
    if (key) pkt->flags |= AV_PKT_FLAG_KEY;
    int r = avcodec_send_packet(v->ctx, pkt);
    av_packet_unref(pkt);
    if (r == AVERROR(EAGAIN)) return LS_AGAIN;   // packet not taken
    return r < 0 ? LS_ERR_DECODE : LS_OK;
}

// Mastering display colour volume and content light level from the decoder's own frame.
static void fill_hdr(ls_frame *out, const AVFrame *f) {
    const AVFrameSideData *sd = av_frame_get_side_data(f, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
    if (sd && sd->size >= sizeof(AVMasteringDisplayMetadata)) {
        const AVMasteringDisplayMetadata *m = (const AVMasteringDisplayMetadata *)sd->data;
        if (m->has_primaries && m->has_luminance) {
            out->has_mastering = 1;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 2; j++) out->display_primaries[i][j] = (uint16_t)scaled(m->display_primaries[i][j], 50000.0, 65535.0);
            for (int j = 0; j < 2; j++) out->white_point[j] = (uint16_t)scaled(m->white_point[j], 50000.0, 65535.0);
            out->max_luminance = scaled(m->max_luminance, 10000.0, 4294967295.0);
            out->min_luminance = scaled(m->min_luminance, 10000.0, 4294967295.0);
        }
    }
    sd = av_frame_get_side_data(f, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
    if (sd && sd->size >= sizeof(AVContentLightMetadata)) {
        const AVContentLightMetadata *l = (const AVContentLightMetadata *)sd->data;
        out->has_light_level = 1;
        out->max_cll = l->MaxCLL > 65535 ? 65535 : (uint16_t)l->MaxCLL;
        out->max_fall = l->MaxFALL > 65535 ? 65535 : (uint16_t)l->MaxFALL;
    }
}

// Fields common to a decoded frame and a filtered picture. `depth`/`full` come from the frame's format.
static void fill_common(ls_frame *out, const AVFrame *f, int depth, int full) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 3; i++) { out->plane[i] = f->data[i]; out->linesize[i] = f->linesize[i]; }
    out->width = f->width;
    out->height = f->height;
    out->key_frame = (f->flags & AV_FRAME_FLAG_KEY) != 0;
    out->color_matrix = f->colorspace;
    out->color_primaries = f->color_primaries;
    out->color_transfer = f->color_trc;
    out->full_range = full || f->color_range == AVCOL_RANGE_JPEG;
    out->sar_num = f->sample_aspect_ratio.num > 0 && f->sample_aspect_ratio.den > 0 ? f->sample_aspect_ratio.num : 0;
    out->sar_den = out->sar_num ? f->sample_aspect_ratio.den : 1;
    out->bit_depth = depth;
}

// Planar 4:2:0, 8-bit (limited or full range) or 10-bit, is all the deinterlacer is given. 4:4:4 is not.
static int is_filterable(const AVFrame *f) {
    return f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P || f->format == AV_PIX_FMT_YUV420P10LE;
}

// buffer -> bwdif -> buffersink, in the frame's own 4:2:0 format (swscale is off, so no conversion
// can be inserted: a graph that would need one fails to configure). time_base is 1/1, so pts values stay
// the caller's own; bwdif's send_field mode halves the output time base. The filter uses as many slice
// threads as the decoder.
static int build_graph(ls_video *v, const AVFrame *f) {
    if (v->deint == 2) return AVERROR(EINVAL);   // test-only: ls_video_set_deinterlace(v, 2)
    AVRational sar = f->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0) sar = (AVRational){1, 1};
    char args[256];
    snprintf(args, sizeof args, "video_size=%dx%d:pix_fmt=%d:time_base=1/1:pixel_aspect=%d/%d",
             f->width, f->height, f->format, sar.num, sar.den);
    const AVFilter *buffer = avfilter_get_by_name("buffer"), *buffersink = avfilter_get_by_name("buffersink");
    int r = 0;
    AVFilterInOut *outputs = avfilter_inout_alloc(), *inputs = avfilter_inout_alloc();
    v->graph = avfilter_graph_alloc();
    if (!buffer || !buffersink || !outputs || !inputs || !v->graph) { r = AVERROR(ENOMEM); goto done; }
    v->graph->nb_threads = v->ctx->thread_count > 0 ? v->ctx->thread_count : 1;
    if ((r = avfilter_graph_create_filter(&v->src, buffer, "in", args, NULL, v->graph)) < 0) goto done;
    if ((r = avfilter_graph_create_filter(&v->sink, buffersink, "out", NULL, NULL, v->graph)) < 0) goto done;
    outputs->name = av_strdup("in");  outputs->filter_ctx = v->src;  outputs->pad_idx = 0; outputs->next = NULL;
    inputs->name = av_strdup("out");  inputs->filter_ctx = v->sink;  inputs->pad_idx = 0; inputs->next = NULL;
    if (!outputs->name || !inputs->name) { r = AVERROR(ENOMEM); goto done; }
    if ((r = avfilter_graph_parse_ptr(v->graph, "bwdif=mode=send_field:parity=auto:deint=interlaced",
                                      &inputs, &outputs, NULL)) < 0) goto done;
    r = avfilter_graph_config(v->graph, NULL);
done:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (r < 0) free_graph(v);
    else {
        v->graph_w = f->width; v->graph_h = f->height; v->graph_fmt = f->format;
        v->graph_sar_num = sar.num; v->graph_sar_den = sar.den; v->graph_eos_sent = 0;
    }
    return r;
}

int ls_video_deinterlace_available(void) {
    return avfilter_get_by_name("bwdif") && avfilter_get_by_name("buffer") && avfilter_get_by_name("buffersink");
}

int ls_video_set_deinterlace(ls_video *v, int on) {
    if (!v) return LS_ERR_ARG;
    if (on && !ls_video_deinterlace_available()) return LS_ERR_ARG;
    v->deint = on == 2 ? 2 : on != 0;   // 2: test-only, see the header
    return LS_OK;
}

// Halves a filter pts (bwdif's send_field output time base is half the input's), rounding toward -inf.
static int64_t half_pts(int64_t pts) {
    if (pts == AV_NOPTS_VALUE) return LS_NOPTS;
    return pts >= 0 ? pts / 2 : -((-(pts + 1)) / 2) - 1;
}

// Whether `f` no longer fits the live graph (size, format or sample aspect changed).
static int graph_params_changed(const ls_video *v, const AVFrame *f) {
    AVRational sar = f->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0) sar = (AVRational){1, 1};
    return f->width != v->graph_w || f->height != v->graph_h || f->format != v->graph_fmt ||
           sar.num != v->graph_sar_num || sar.den != v->graph_sar_den;
}

// Builds the graph if there is none and gives it `f` (the reference is taken and `f` is unreferenced).
static int push_to_graph(ls_video *v, AVFrame *f) {
    if (!v->graph && build_graph(v, f) < 0) { av_frame_unref(f); return LS_ERR_FILTER; }
    f->pts = f->best_effort_timestamp;   // AV_NOPTS_VALUE stays that way
    int pr = av_buffersrc_add_frame_flags(v->src, f, 0);
    av_frame_unref(f);
    return pr < 0 ? LS_ERR_FILTER : LS_OK;
}

int ls_video_receive(ls_video *v, ls_frame *out) {
    if (!v || !out) return LS_ERR_ARG;
    av_frame_unref(v->frame);
    av_frame_unref(v->fframe);
    for (;;) {
        // 1. A picture already waiting in the filter.
        if (v->graph) {
            int r = av_buffersink_get_frame(v->sink, v->fframe);
            if (r >= 0) {
                AVFrame *g = v->fframe;
                fill_common(out, g, g->format == AV_PIX_FMT_YUV420P10LE ? 10 : 8, g->format == AV_PIX_FMT_YUVJ420P);
                out->pts = half_pts(g->pts);
                out->duration = 0;
                out->interlaced = 0;
                out->top_field_first = 0;
                out->deinterlaced = 1;
                return 1;
            }
            int drained = r == AVERROR_EOF || (r == AVERROR(EAGAIN) && v->graph_eos_sent);
            if (!drained && r != AVERROR(EAGAIN)) return LS_ERR_FILTER;
            if (drained) {
                if (!v->held->buf[0]) return LS_EOF;   // flushed and nothing more to come
                // The old graph is empty. A held frame the filter can take gets a new graph; one it cannot
                // (4:4:4, say) goes straight through, via the decode step below.
                free_graph(v);
                if (is_filterable(v->held)) {
                    if (push_to_graph(v, v->held) != LS_OK) return LS_ERR_FILTER;
                } else {
                    av_frame_move_ref(v->frame, v->held);
                }
                continue;
            }
        }
        // 2. Otherwise decode one frame.
        int r = v->frame->buf[0] ? 0 : avcodec_receive_frame(v->ctx, v->frame);   // a drained-and-held frame is already in place
        if (r == AVERROR(EAGAIN)) return LS_OK;
        if (r == AVERROR_EOF) {
            if (!v->graph) return LS_EOF;
            if (!v->graph_eos_sent) {
                v->graph_eos_sent = 1;
                if (av_buffersrc_add_frame_flags(v->src, NULL, 0) < 0) return LS_ERR_FILTER;
            }
            continue;   // drain the sink
        }
        if (r < 0) return LS_ERR_DECODE;
        AVFrame *f = v->frame;
        int full = 0, depth = 8, c444 = 0;
        if (f->format == AV_PIX_FMT_YUVJ420P) full = 1;
        else if (f->format == AV_PIX_FMT_YUV420P10LE) depth = 10;
        else if (f->format == AV_PIX_FMT_YUV420P12LE) depth = 12;
        else if (f->format == AV_PIX_FMT_YUV444P10LE) { depth = 10; c444 = 1; }
        else if (f->format != AV_PIX_FMT_YUV420P) { av_frame_unref(f); return LS_ERR_FORMAT; }
        int interlaced = (f->flags & AV_FRAME_FLAG_INTERLACED) != 0;
        if (v->deint && interlaced) v->seen_interlaced = 1;
        if (v->deint && v->graph && !is_filterable(f)) {
            // The live graph still holds filtered pictures with earlier timestamps; drain it before this
            // frame (which bypasses the filter) goes out, or they would come out later, out of order.
            av_frame_move_ref(v->held, f);
            if (!v->graph_eos_sent) {
                v->graph_eos_sent = 1;
                if (av_buffersrc_add_frame_flags(v->src, NULL, 0) < 0) return LS_ERR_FILTER;
            }
            continue;
        }
        if (v->deint && v->seen_interlaced && is_filterable(f)) {
            if (v->graph && graph_params_changed(v, f)) {
                // The filter cannot follow a change: drain the old graph first (its pictures come out
                // before any from the new one), keeping this frame until it is empty.
                av_frame_move_ref(v->held, f);
                if (!v->graph_eos_sent) {
                    v->graph_eos_sent = 1;
                    if (av_buffersrc_add_frame_flags(v->src, NULL, 0) < 0) return LS_ERR_FILTER;
                }
                continue;
            }
            int pr = push_to_graph(v, f);
            if (pr != LS_OK) return pr;
            continue;
        }
        // Straight through.
        fill_common(out, f, depth, full);
        out->chroma_444 = c444;   // filtered pictures leave chroma_444 0 (fill_common memsets): correct, 4:4:4 is never filtered
        out->pts = f->best_effort_timestamp == AV_NOPTS_VALUE ? LS_NOPTS : f->best_effort_timestamp;
        out->duration = f->duration;
        out->interlaced = interlaced;
        out->top_field_first = (f->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST) != 0;
        fill_hdr(out, f);
        return 1;
    }
}

void ls_video_flush(ls_video *v) {
    if (!v || !v->ctx) return;
    avcodec_flush_buffers(v->ctx);
    free_graph(v);   // the filter has no flush; a fresh graph is built from the next interlaced frame
    av_frame_unref(v->frame);
    av_frame_unref(v->fframe);
    av_frame_unref(v->held);
}

// ---- Container reading ----

#define LS_IO_BUFFER 65536

struct ls_reader {
    AVFormatContext *fmt;
    AVIOContext *io;
    AVPacket *pkt;
    void *opaque;
    ls_read_fn read;
    int64_t total, pos;
    int io_error;   // set when the caller's read callback returned negative
    unsigned dovi_count;   // nb_streams at open; TS adds streams mid-file, which the table below does not cover
    uint8_t *dovi;  // dovi_count * 32 bytes (24-byte record + flag): each stream's serialised dvcC/dvvC record, filled at open
};

static int reader_read(void *p, uint8_t *buf, int size) {
    ls_reader *r = p;
    int n = r->read(r->opaque, r->pos, buf, size);
    if (n < 0) { r->io_error = 1; return AVERROR(EIO); }
    if (n == 0) return AVERROR_EOF;
    r->pos += n;
    return n;
}

static int64_t reader_seek(void *p, int64_t offset, int whence) {
    ls_reader *r = p;
    if (whence & AVSEEK_SIZE) return r->total >= 0 ? r->total : AVERROR(ENOSYS);
    whence &= ~AVSEEK_FORCE;
    int64_t target;
    switch (whence) {
    case SEEK_SET: target = offset; break;
    case SEEK_CUR: target = r->pos + offset; break;
    case SEEK_END:
        if (r->total < 0) return AVERROR(ENOSYS);
        target = r->total + offset; break;
    default: return AVERROR(EINVAL);
    }
    if (target < 0) return AVERROR(EINVAL);
    r->pos = target;
    return target;
}

void ls_reader_close(ls_reader *r) {
    if (!r) return;
    if (r->fmt) avformat_close_input(&r->fmt);   // custom I/O: the AVIOContext stays ours
    if (r->io) { av_freep(&r->io->buffer); avio_context_free(&r->io); }
    av_packet_free(&r->pkt);
    free(r->dovi);
    free(r);
}

// Leading-bytes check per container kind (`n` bytes of the file are in `h`).
static int signature_matches(int container, const uint8_t *h, int n) {
    switch (container) {
    case LS_CONTAINER_AVI:
        return n >= 12 && memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "AVI ", 4) == 0;
    case LS_CONTAINER_MOV: {
        if (n < 8) return 0;
        static const char *const kinds[] = { "ftyp", "moov", "mdat", "free", "wide", "skip", "pnot" };
        for (size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) if (memcmp(h + 4, kinds[i], 4) == 0) return 1;
        return 0;
    }
    case LS_CONTAINER_MPEGTS:   // 188-byte packets, or 192 with a 4-byte timestamp prefix
        if (n >= 189 && h[0] == 0x47 && h[188] == 0x47) return 1;
        return n >= 197 && h[4] == 0x47 && h[196] == 0x47;
    case LS_CONTAINER_MPEGPS:
        return n >= 4 && h[0] == 0 && h[1] == 0 && h[2] == 1 && h[3] == 0xBA;
    default: return 0;
    }
}

// Comma-separated names of every decoder in this build except HEVC, as a fresh av_malloc'd string the caller owns;
// NULL if it cannot be allocated.
static char *discovery_decoder_whitelist(void) {
    AVBPrint bp;
    av_bprint_init(&bp, 0, AV_BPRINT_SIZE_UNLIMITED);
    const AVCodec *codec;
    void *it = NULL;
    while ((codec = av_codec_iterate(&it))) {
        if (!av_codec_is_decoder(codec) || codec->id == AV_CODEC_ID_HEVC) continue;
        av_bprintf(&bp, "%s%s", bp.len ? "," : "", codec->name);
    }
    char *names = NULL;
    if (av_bprint_finalize(&bp, &names) < 0) return NULL;
    return names;
}

ls_reader *ls_reader_open(void *opaque, ls_read_fn read, int64_t total_size, int container, int *err) {
    int dummy;
    if (!err) err = &dummy;
    *err = LS_ERR_ARG;
    if (!read) return NULL;
    pthread_once(&log_once, quiet_logs);
    // Forcing a demuxer would report any bytes as "invalid data", so check the leading bytes
    // first to tell "not this container" from "a damaged one".
    const char *fmt_name = container == LS_CONTAINER_AVI ? "avi" : container == LS_CONTAINER_MOV ? "mov"
                         : container == LS_CONTAINER_MPEGTS ? "mpegts" : container == LS_CONTAINER_MPEGPS ? "mpeg" : NULL;
    if (!fmt_name) return NULL;   // *err stays LS_ERR_ARG
    uint8_t head[200];
    int need = container == LS_CONTAINER_MPEGTS ? 200 : container == LS_CONTAINER_AVI ? 12 : 12;
    int got = 0;
    while (got < need) {
        int n = read(opaque, got, head + got, need - got);
        if (n < 0) { *err = LS_ERR_IO; return NULL; }
        if (n == 0) break;
        got += n;
    }
    if (!signature_matches(container, head, got)) { *err = LS_ERR_UNRECOGNISED; return NULL; }
    ls_reader *r = calloc(1, sizeof *r);
    if (!r) { *err = LS_ERR_ALLOC; return NULL; }
    r->opaque = opaque; r->read = read; r->total = total_size;
    uint8_t *buf = av_malloc(LS_IO_BUFFER);
    r->pkt = av_packet_alloc();
    if (buf) r->io = avio_alloc_context(buf, LS_IO_BUFFER, 0, r, reader_read, NULL, reader_seek);
    r->fmt = avformat_alloc_context();
    if (!buf || !r->io || !r->pkt || !r->fmt) {
        if (!r->io) av_free(buf);
        *err = LS_ERR_ALLOC; ls_reader_close(r); return NULL;
    }
    r->fmt->pb = r->io;
    r->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    // Discovery (avformat_find_stream_info) opens a decoder for each stream it can and then copies what the
    // decoder learned into the stream: the SPS's colour would overwrite the container's (a PQ tag that exists only in
    // an MP4 colr box becomes "unspecified"). Whitelist every built decoder except HEVC so discovery never opens it;
    // the Swift side reads HEVC facts from the container as it always did. The list is one string per reader:
    // avformat_free_context frees it as an option of the context.
    r->fmt->codec_whitelist = discovery_decoder_whitelist();
    if (!r->fmt->codec_whitelist) { *err = LS_ERR_ALLOC; ls_reader_close(r); return NULL; }
    const AVInputFormat *demuxer = av_find_input_format(fmt_name);
    // Broadcast TS and PS can start with audio only or a late PMT: give discovery a bounded 4 MiB / 5 s to find every stream.
    if (container == LS_CONTAINER_MPEGTS || container == LS_CONTAINER_MPEGPS) {
        r->fmt->probesize = 4 << 20;
        r->fmt->max_analyze_duration = 5 * AV_TIME_BASE;
    }
    int rc = demuxer ? avformat_open_input(&r->fmt, NULL, demuxer, NULL) : AVERROR_DEMUXER_NOT_FOUND;
    if (rc >= 0) rc = avformat_find_stream_info(r->fmt, NULL);   // on failure open_input frees fmt itself
    if (rc < 0) {
        *err = r->io_error ? LS_ERR_IO : LS_ERR_MALFORMED;
        ls_reader_close(r);
        return NULL;
    }
    // Dolby Vision: FFmpeg parses dvcC/dvvC into a struct; hand Swift the 24-byte record it reads.
    r->dovi_count = r->fmt->nb_streams;
    r->dovi = calloc(r->dovi_count ? r->dovi_count : 1, 32);
    if (!r->dovi) { *err = LS_ERR_ALLOC; ls_reader_close(r); return NULL; }
    for (unsigned i = 0; i < r->fmt->nb_streams; i++) {
        const AVCodecParameters *cp = r->fmt->streams[i]->codecpar;
        const AVPacketSideData *sd = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
        if (!sd || sd->size < sizeof(AVDOVIDecoderConfigurationRecord)) continue;
        const AVDOVIDecoderConfigurationRecord *c = (const AVDOVIDecoderConfigurationRecord *)sd->data;
        uint8_t *b = r->dovi + 32 * i;
        b[0] = c->dv_version_major; b[1] = c->dv_version_minor;
        b[2] = (uint8_t)((c->dv_profile << 1) | ((c->dv_level >> 5) & 1));
        b[3] = (uint8_t)(((c->dv_level & 0x1F) << 3) | (c->rpu_present_flag << 2) | (c->el_present_flag << 1) | c->bl_present_flag);
        b[4] = (uint8_t)(c->dv_bl_signal_compatibility_id << 4);
        b[31] = 1;   // presence flag, outside the 24-byte record
    }
    // io_error stays set if the AVI demuxer swallowed a failed read (it tolerates an unreadable
    // index at the end of the file): FFmpeg's I/O layer keeps such an error, so the failure
    // is reported by the first ls_reader_next/seek instead of being lost or mislabelled.
    *err = LS_OK;
    return r;
}

int ls_reader_stream_count(ls_reader *r) { return r && r->fmt ? (int)r->fmt->nb_streams : 0; }

int ls_reader_stream(ls_reader *r, int index, ls_stream *out) {
    if (!r || !out || index < 0 || index >= ls_reader_stream_count(r)) return LS_ERR_ARG;
    const AVStream *st = r->fmt->streams[index];
    const AVCodecParameters *cp = st->codecpar;
    memset(out, 0, sizeof *out);
    out->kind = cp->codec_type == AVMEDIA_TYPE_VIDEO ? LS_STREAM_VIDEO
              : cp->codec_type == AVMEDIA_TYPE_AUDIO ? LS_STREAM_AUDIO
              : cp->codec_type == AVMEDIA_TYPE_SUBTITLE ? LS_STREAM_SUBTITLE : LS_STREAM_OTHER;
    if (out->kind == LS_STREAM_VIDEO) {
        int code = cp->codec_id == AV_CODEC_ID_MPEG4 ? LS_VCODEC_MPEG4
                 : cp->codec_id == AV_CODEC_ID_MPEG1VIDEO ? LS_VCODEC_MPEG1
                 : cp->codec_id == AV_CODEC_ID_MPEG2VIDEO ? LS_VCODEC_MPEG2
                 : cp->codec_id == AV_CODEC_ID_MSMPEG4V3 ? LS_VCODEC_MSMPEG4V3 : 0;
        out->video_codec = code && ls_video_available(code) ? code : 0;
    }
    strncpy(out->codec_name, avcodec_get_name(cp->codec_id), sizeof out->codec_name - 1);
    out->codec_tag = cp->codec_tag;
    out->width = cp->width; out->height = cp->height;
    out->sample_rate = cp->sample_rate; out->channels = cp->ch_layout.nb_channels;
    out->block_align = cp->block_align; out->bits_per_coded_sample = cp->bits_per_coded_sample;
    out->bit_rate = cp->bit_rate;
    out->time_base_num = st->time_base.num; out->time_base_den = st->time_base.den;
    out->duration = st->duration == AV_NOPTS_VALUE ? LS_NOPTS : st->duration;
    out->extradata = cp->extradata; out->extradata_size = cp->extradata_size;
    out->color_primaries = cp->color_primaries == AVCOL_PRI_UNSPECIFIED ? 2 : cp->color_primaries;
    out->color_transfer = cp->color_trc == AVCOL_TRC_UNSPECIFIED ? 2 : cp->color_trc;
    out->color_matrix = cp->color_space == AVCOL_SPC_UNSPECIFIED ? 2 : cp->color_space;
    out->full_range = cp->color_range == AVCOL_RANGE_JPEG;
    out->attached_pic = (st->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
    if (r->dovi && (unsigned)index < r->dovi_count && r->dovi[32 * index + 31]) {
        out->has_dovi = 1; out->dovi_record = r->dovi + 32 * index; out->dovi_record_size = 24;
    }
    out->start_time = st->start_time == AV_NOPTS_VALUE ? LS_NOPTS : st->start_time;
    const AVPacketSideData *dm = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (dm && dm->size >= 9 * sizeof(int32_t)) {
        double angle = -av_display_rotation_get((const int32_t *)dm->data);   // FFmpeg reports counter-clockwise
        if (angle == angle) {   // NaN for a singular matrix
            long deg = lround(angle / 90.0) * 90;
            out->rotation = (int)(((deg % 360) + 360) % 360);
        }
    }
    const AVPacketSideData *md = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    if (md && md->size >= sizeof(AVMasteringDisplayMetadata)) {
        const AVMasteringDisplayMetadata *m = (const AVMasteringDisplayMetadata *)md->data;
        if (m->has_primaries) {
            for (int c = 0; c < 3; c++) for (int k = 0; k < 2; k++) out->mastering[c * 2 + k] = av_q2d(m->display_primaries[c][k]);
            out->mastering[6] = av_q2d(m->white_point[0]); out->mastering[7] = av_q2d(m->white_point[1]);
        }
        if (m->has_luminance) { out->mastering[8] = av_q2d(m->max_luminance); out->mastering[9] = av_q2d(m->min_luminance); }
        out->has_mastering = m->has_primaries || m->has_luminance;
    }
    const AVPacketSideData *cl = av_packet_side_data_get(cp->coded_side_data, cp->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
    if (cl && cl->size >= sizeof(AVContentLightMetadata)) {
        const AVContentLightMetadata *c = (const AVContentLightMetadata *)cl->data;
        out->max_cll = (int)c->MaxCLL; out->max_fall = (int)c->MaxFALL;
    }
    out->program_id = -1;
    for (unsigned pi = 0; pi < r->fmt->nb_programs && out->program_id < 0; pi++) {
        const AVProgram *pg = r->fmt->programs[pi];
        for (unsigned si = 0; si < pg->nb_stream_indexes; si++)
            if ((int)pg->stream_index[si] == index) { out->program_id = pg->id; break; }
    }
    const AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
    if (lang && lang->value) strncpy(out->language, lang->value, sizeof out->language - 1);
    return LS_OK;
}

int ls_reader_next(ls_reader *r, ls_packet *out) {
    if (!r || !out) return LS_ERR_ARG;
    av_packet_unref(r->pkt);
    if (r->io_error) return LS_ERR_IO;   // sticky: a failed read poisons the reader
    int rc = av_read_frame(r->fmt, r->pkt);
    if (r->io_error) return LS_ERR_IO;
    if (rc == AVERROR_EOF) return LS_EOF;
    if (rc < 0) return LS_ERR_MALFORMED;
    AVPacket *p = r->pkt;
    out->stream = p->stream_index;
    out->data = p->data; out->size = p->size;
    out->pts = p->pts == AV_NOPTS_VALUE ? LS_NOPTS : p->pts;
    out->dts = p->dts == AV_NOPTS_VALUE ? LS_NOPTS : p->dts;
    out->duration = p->duration;
    out->key = (p->flags & AV_PKT_FLAG_KEY) != 0;
    out->discard = (p->flags & AV_PKT_FLAG_DISCARD) != 0;
    out->new_extradata = NULL; out->new_extradata_size = 0;
    size_t nx = 0;
    uint8_t *xd = av_packet_get_side_data(p, AV_PKT_DATA_NEW_EXTRADATA, &nx);
    if (xd && nx > 0) { out->new_extradata = xd; out->new_extradata_size = (int)nx; }
    return 1;
}

int ls_reader_seek(ls_reader *r, int stream, int64_t timestamp) {
    if (!r || stream < 0 || stream >= ls_reader_stream_count(r)) return LS_ERR_ARG;
    av_packet_unref(r->pkt);
    if (r->io_error) return LS_ERR_IO;
    int rc = av_seek_frame(r->fmt, stream, timestamp, AVSEEK_FLAG_BACKWARD);
    if (r->io_error) return LS_ERR_IO;
    // A target before the first keyframe has nothing at or before it: land on the first keyframe after.
    if (rc < 0) {
        rc = av_seek_frame(r->fmt, stream, timestamp, 0);
        if (r->io_error) return LS_ERR_IO;
    }
    return rc < 0 ? LS_ERR_MALFORMED : LS_OK;
}

int ls_reader_seek_byte(ls_reader *r, int64_t pos) {
    if (!r || pos < 0) return LS_ERR_ARG;
    av_packet_unref(r->pkt);
    if (r->io_error) return LS_ERR_IO;
    int rc = avformat_seek_file(r->fmt, -1, INT64_MIN, pos, INT64_MAX, AVSEEK_FLAG_BYTE);
    if (r->io_error) return LS_ERR_IO;
    return rc < 0 ? LS_ERR_MALFORMED : LS_OK;
}

// ---- Image subtitles ----
struct ls_sub {
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVSubtitle sub;
    int have_sub;
    int *valid;      // indices into sub.rects of the usable bitmap rects
    int valid_count;
};

static enum AVCodecID sub_codec_id(int codec) {
    return codec == LS_SCODEC_PGS ? AV_CODEC_ID_HDMV_PGS_SUBTITLE
         : codec == LS_SCODEC_DVDSUB ? AV_CODEC_ID_DVD_SUBTITLE : AV_CODEC_ID_NONE;
}

int ls_sub_available(int codec) {
    pthread_once(&log_once, quiet_logs);
    enum AVCodecID id = sub_codec_id(codec);
    return id != AV_CODEC_ID_NONE && avcodec_find_decoder(id) != NULL;
}

static void sub_release(ls_sub *s) {
    if (s->have_sub) { avsubtitle_free(&s->sub); s->have_sub = 0; }
    free(s->valid); s->valid = NULL; s->valid_count = 0;
}

ls_sub *ls_sub_open(int codec, const uint8_t *extradata, int extradata_size) {
    pthread_once(&log_once, quiet_logs);
    enum AVCodecID id = sub_codec_id(codec);
    if (id == AV_CODEC_ID_NONE) return NULL;
    const AVCodec *c = avcodec_find_decoder(id);
    if (!c) return NULL;
    ls_sub *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->ctx = avcodec_alloc_context3(c);
    s->pkt = av_packet_alloc();
    if (!s->ctx || !s->pkt) { ls_sub_close(s); return NULL; }
    if (extradata && extradata_size > 0) {
        s->ctx->extradata = av_mallocz((size_t)extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!s->ctx->extradata) { ls_sub_close(s); return NULL; }
        memcpy(s->ctx->extradata, extradata, (size_t)extradata_size);
        s->ctx->extradata_size = extradata_size;
    }
    // PGS sizes its bitmaps from the stream: with max_pixels set, a canvas over the cap is refused (ff_set_dimensions)
    // before FFmpeg allocates anything. VobSub rects come out at <= ~16 MB, so the post-filter in ls_sub_decode covers them.
    s->ctx->max_pixels = 4096 * 2304;
    if (avcodec_open2(s->ctx, c, NULL) < 0) { ls_sub_close(s); return NULL; }
    return s;
}

int ls_sub_decode(ls_sub *s, const uint8_t *data, int size, int64_t pts, ls_sub_set *out) {
    if (!s || !out || (size > 0 && !data) || size < 0) return LS_ERR_ARG;
    sub_release(s);
    memset(out, 0, sizeof *out);
    out->pts = pts;
    if (size == 0) return 0;
    // FFmpeg reads a little past the packet end, so the bytes must sit in padded storage.
    if (av_new_packet(s->pkt, size) < 0) return LS_ERR_ALLOC;
    memcpy(s->pkt->data, data, (size_t)size);
    s->pkt->pts = pts;
    int got = 0;
    int r = avcodec_decode_subtitle2(s->ctx, &s->sub, &got, s->pkt);
    av_packet_unref(s->pkt);
    if (r < 0) { if (got) avsubtitle_free(&s->sub); return LS_ERR_DECODE; }
    if (!got) return 0;
    s->have_sub = 1;
    if (s->sub.num_rects > 0) {
        s->valid = malloc(sizeof(int) * s->sub.num_rects);
        if (!s->valid) { sub_release(s); return LS_ERR_ALLOC; }
        for (unsigned i = 0; i < s->sub.num_rects; i++) {
            const AVSubtitleRect *r2 = s->sub.rects[i];
            if (!r2 || r2->type != SUBTITLE_BITMAP || !r2->data[0] || !r2->data[1]) continue;
            if (r2->w <= 0 || r2->h <= 0 || (int64_t)r2->w * r2->h > 4096LL * 2304) continue;
            s->valid[s->valid_count++] = (int)i;
        }
    }
    out->start_display_ms = s->sub.start_display_time;
    out->end_display_ms = s->sub.end_display_time;
    out->canvas_width = s->ctx->width > 0 ? s->ctx->width : 0;
    out->canvas_height = s->ctx->height > 0 ? s->ctx->height : 0;
    out->rect_count = s->valid_count;
    return 1;
}

int ls_sub_rect_at(ls_sub *s, int index, ls_sub_rect *out) {
    if (!s || !out || !s->have_sub || index < 0 || index >= s->valid_count) return LS_ERR_ARG;
    const AVSubtitleRect *r = s->sub.rects[s->valid[index]];
    memset(out, 0, sizeof *out);
    out->x = r->x; out->y = r->y; out->w = r->w; out->h = r->h;
    out->indices = r->data[0]; out->linesize = r->linesize[0];
    int n = r->nb_colors < 0 ? 0 : r->nb_colors > 256 ? 256 : r->nb_colors;
    const uint32_t *p = (const uint32_t *)r->data[1];
    for (int i = 0; i < n; i++) {
        uint32_t v = p[i];   // 0xAARRGGBB
        out->palette[i] = (v & 0xFF000000u) | ((v & 0xFFu) << 16) | (v & 0xFF00u) | ((v >> 16) & 0xFFu);
    }
    out->palette_count = n;
    out->forced = (r->flags & AV_SUBTITLE_FLAG_FORCED) ? 1 : 0;
    return LS_OK;
}

void ls_sub_flush(ls_sub *s) {
    if (!s) return;
    sub_release(s);
    if (s->ctx) avcodec_flush_buffers(s->ctx);
}

void ls_sub_close(ls_sub *s) {
    if (!s) return;
    sub_release(s);
    avcodec_free_context(&s->ctx);
    av_packet_free(&s->pkt);
    free(s);
}
