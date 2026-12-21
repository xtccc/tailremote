#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <x264.h>

#define TR_DRM_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_DRM_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_DRM_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_DRM_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_DRM_FOURCC('X', 'B', '2', '4')

typedef struct {
    x264_t *enc;
    x264_param_t param;
    x264_picture_t pic_in;
    x264_picture_t pic_out;
    bool pic_allocated;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    tr_packet_cb on_pkt;
    void *userdata;
    pthread_mutex_t lock;
    uint8_t *packet_buf;
    size_t packet_cap;
    bool first_frame;
    int64_t frame_index;
} tr_x264_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static inline uint8_t clamp_u8(int v, int lo, int hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

/* Convert packed RGBX/BGRX into planar limited-range BT.709 I420. */
static void rgb32_to_i420_bt709(const uint8_t *src, uint32_t src_stride,
                                uint32_t src_w, uint32_t src_h,
                                uint32_t drm_format,
                                uint32_t dst_w, uint32_t dst_h,
                                uint8_t *dst_y, uint32_t y_pitch,
                                uint8_t *dst_u, uint32_t u_pitch,
                                uint8_t *dst_v, uint32_t v_pitch) {
    const bool is_rgbx = (drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;
    const bool same_size = (src_w == dst_w && src_h == dst_h);

    for (uint32_t dy = 0; dy < dst_h; dy += 2U) {
        uint32_t sy0, sy1;
        if (same_size) {
            sy0 = dy;
            sy1 = (dy + 1U < src_h) ? dy + 1U : sy0;
        } else {
            sy0 = (uint32_t)(((uint64_t)dy * src_h) / dst_h);
            sy1 = (uint32_t)(((uint64_t)(dy + 1U) * src_h) / dst_h);
            if (sy0 >= src_h) sy0 = src_h - 1U;
            if (sy1 >= src_h) sy1 = src_h - 1U;
        }
        const uint8_t *row0 = src + (size_t)sy0 * src_stride;
        const uint8_t *row1 = src + (size_t)sy1 * src_stride;
        uint8_t *y0 = dst_y + (size_t)dy * y_pitch;
        uint8_t *y1 = (dy + 1U < dst_h) ? (y0 + y_pitch) : NULL;
        uint8_t *u_row = dst_u + (size_t)(dy >> 1) * u_pitch;
        uint8_t *v_row = dst_v + (size_t)(dy >> 1) * v_pitch;

        for (uint32_t dx = 0; dx < dst_w; dx += 2U) {
            const uint32_t x1 = dx + 1U;
            uint32_t sx0, sx1;
            if (same_size) {
                sx0 = dx;
                sx1 = (x1 < src_w) ? x1 : sx0;
            } else {
                sx0 = (uint32_t)(((uint64_t)dx * src_w) / dst_w);
                sx1 = (uint32_t)(((uint64_t)x1 * src_w) / dst_w);
                if (sx0 >= src_w) sx0 = src_w - 1U;
                if (sx1 >= src_w) sx1 = src_w - 1U;
            }

            const uint8_t *p00 = row0 + (size_t)sx0 * 4U;
            const uint8_t *p01 = row0 + (size_t)sx1 * 4U;
            const uint8_t *p10 = row1 + (size_t)sx0 * 4U;
            const uint8_t *p11 = row1 + (size_t)sx1 * 4U;

            int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            y0[dx] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            if (x1 < dst_w) {
                y0[x1] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            }
            if (y1) {
                y1[dx] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
                if (x1 < dst_w) {
                    y1[x1] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);
                }
            }

            int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
            const uint32_t cx = dx >> 1;
            u_row[cx] = clamp_u8(((-26 * r_avg - 86 * g_avg + 112 * b_avg + 128) >> 8) + 128, 16, 240);
            v_row[cx] = clamp_u8(((112 * r_avg - 102 * g_avg - 10 * b_avg + 128) >> 8) + 128, 16, 240);
        }
    }
}

void *tr_x264_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->codec != TR_CODEC_H264) {
        return NULL;
    }
    if (cfg->width < 16 || cfg->height < 16 || cfg->width > 8192 || cfg->height > 8192) {
        return NULL;
    }
    /* H.264 4:2:0 requires even luma dimensions. */
    uint32_t w = cfg->width & ~1U;
    uint32_t h = cfg->height & ~1U;
    if (w < 16 || h < 16) {
        return NULL;
    }

    tr_x264_ctx_t *ctx = (tr_x264_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }
    pthread_mutex_init(&ctx->lock, NULL);
    ctx->width = w;
    ctx->height = h;
    ctx->fps = cfg->fps > 0 ? cfg->fps : 60U;
    ctx->bitrate_bps = cfg->bitrate_bps > 0 ? cfg->bitrate_bps : 8000000U;
    ctx->on_pkt = on_pkt;
    ctx->userdata = userdata;
    ctx->first_frame = true;

    x264_param_t *p = &ctx->param;
    if (x264_param_default_preset(p, "ultrafast", "zerolatency") < 0) {
        goto fail;
    }
    if (x264_param_apply_profile(p, "main") < 0) {
        goto fail;
    }
    p->i_log_level = X264_LOG_NONE;
    p->i_width = (int)w;
    p->i_height = (int)h;
    p->i_fps_num = (int)ctx->fps;
    p->i_fps_den = 1;
    p->i_csp = X264_CSP_I420;
    p->i_threads = X264_THREADS_AUTO;
    p->b_annexb = 1;
    p->b_repeat_headers = 1;
    p->b_vfr_input = 0;
    p->b_intra_refresh = 0;
    p->i_keyint_max = (int)(ctx->fps * 2U);
    p->i_keyint_min = (int)ctx->fps;
    p->i_bframe = 0;
    p->rc.i_rc_method = X264_RC_ABR;
    uint32_t kbps = ctx->bitrate_bps / 1000U;
    if (kbps < 100U) kbps = 100U;
    p->rc.i_bitrate = (int)kbps;
    p->rc.i_vbv_max_bitrate = (int)kbps;
    p->rc.i_vbv_buffer_size = (int)kbps;
    /* Match the BT.709 limited-range conversion above. */
    p->vui.b_fullrange = 0;
    p->vui.i_colorprim = 1;
    p->vui.i_transfer = 1;
    p->vui.i_colmatrix = 1;

    ctx->enc = x264_encoder_open(p);
    if (!ctx->enc) {
        goto fail;
    }
    if (x264_picture_alloc(&ctx->pic_in, X264_CSP_I420, (int)w, (int)h) < 0) {
        goto fail;
    }
    ctx->pic_allocated = true;
    ctx->pic_in.i_type = X264_TYPE_AUTO;
    ctx->pic_in.i_pts = 0;
    return ctx;

fail:
    if (ctx->enc) {
        x264_encoder_close(ctx->enc);
    }
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
    return NULL;
}

int tr_x264_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_x264_ctx_t *ctx = (tr_x264_ctx_t *)ctx_ptr;
    if (!ctx || !frame || !ctx->enc) {
        return -1;
    }
    if (frame->width == 0 || frame->height == 0) {
        return -1;
    }
    if (frame->is_dmabuf || !frame->shm_data) {
        return -1;
    }

    pthread_mutex_lock(&ctx->lock);
    const uint8_t *src = (const uint8_t *)frame->shm_data;
    uint32_t src_stride = frame->stride ? frame->stride : frame->width * 4U;
    rgb32_to_i420_bt709(src, src_stride,
                        frame->width, frame->height, frame->drm_format,
                        ctx->width, ctx->height,
                        ctx->pic_in.img.plane[0], (uint32_t)ctx->pic_in.img.i_stride[0],
                        ctx->pic_in.img.plane[1], (uint32_t)ctx->pic_in.img.i_stride[1],
                        ctx->pic_in.img.plane[2], (uint32_t)ctx->pic_in.img.i_stride[2]);
    ctx->pic_in.i_pts = ctx->frame_index++;
    if (force_idr || ctx->first_frame) {
        ctx->pic_in.i_type = X264_TYPE_IDR;
    } else {
        ctx->pic_in.i_type = X264_TYPE_AUTO;
    }

    double t0 = mono_ms();
    x264_nal_t *nals = NULL;
    int nal_count = 0;
    int size = x264_encoder_encode(ctx->enc, &nals, &nal_count, &ctx->pic_in, &ctx->pic_out);
    if (size < 0) {
        pthread_mutex_unlock(&ctx->lock);
        return -1;
    }
    if (size > 0 && nal_count > 0) {
        size_t total = 0;
        for (int i = 0; i < nal_count; i++) {
            if (nals[i].i_payload > 0) {
                total += (size_t)nals[i].i_payload;
            }
        }
        if (total > 0) {
            if (ctx->packet_cap < total) {
                uint8_t *nb = (uint8_t *)realloc(ctx->packet_buf, total);
                if (!nb) {
                    pthread_mutex_unlock(&ctx->lock);
                    return -1;
                }
                ctx->packet_buf = nb;
                ctx->packet_cap = total;
            }
            size_t pos = 0;
            for (int i = 0; i < nal_count; i++) {
                if (nals[i].i_payload <= 0) continue;
                memcpy(ctx->packet_buf + pos, nals[i].p_payload, (size_t)nals[i].i_payload);
                pos += (size_t)nals[i].i_payload;
            }
            tr_encoded_pkt_t pkt;
            pkt.data = ctx->packet_buf;
            pkt.size = pos;
            pkt.pts_us = frame->pts_us;
            pkt.is_keyframe = ctx->pic_out.b_keyframe != 0;
            pkt.encode_ms = mono_ms() - t0;
            ctx->on_pkt(&pkt, ctx->userdata);
        }
        ctx->first_frame = false;
    }
    pthread_mutex_unlock(&ctx->lock);
    return 0;
}

int tr_x264_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_x264_ctx_t *ctx = (tr_x264_ctx_t *)ctx_ptr;
    if (!ctx || !ctx->enc || bitrate_bps == 0) {
        return -1;
    }
    if (bitrate_bps < 200000U) bitrate_bps = 200000U;
    pthread_mutex_lock(&ctx->lock);
    ctx->bitrate_bps = bitrate_bps;
    uint32_t kbps = bitrate_bps / 1000U;
    ctx->param.rc.i_bitrate = (int)kbps;
    ctx->param.rc.i_vbv_max_bitrate = (int)kbps;
    ctx->param.rc.i_vbv_buffer_size = (int)kbps;
    int rc = x264_encoder_reconfig(ctx->enc, &ctx->param);
    pthread_mutex_unlock(&ctx->lock);
    return rc < 0 ? -1 : 0;
}

const char *tr_x264_backend_name(const void *ctx_ptr) {
    (void)ctx_ptr;
    return "x264_h264";
}

bool tr_x264_supports_hevc(void) {
    return false;
}

bool tr_x264_probe(bool *has_h264, bool *has_hevc) {
    if (has_h264) *has_h264 = true;
    if (has_hevc) *has_hevc = false;
    return true;
}

void tr_x264_destroy(void *ctx_ptr) {
    tr_x264_ctx_t *ctx = (tr_x264_ctx_t *)ctx_ptr;
    if (!ctx) {
        return;
    }
    pthread_mutex_lock(&ctx->lock);
    if (ctx->enc) {
        x264_encoder_close(ctx->enc);
        ctx->enc = NULL;
    }
    if (ctx->pic_allocated) {
        x264_picture_clean(&ctx->pic_in);
        ctx->pic_allocated = false;
    }
    free(ctx->packet_buf);
    ctx->packet_buf = NULL;
    pthread_mutex_unlock(&ctx->lock);
    pthread_mutex_destroy(&ctx->lock);
    free(ctx);
}
