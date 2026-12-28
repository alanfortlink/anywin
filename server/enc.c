#define _GNU_SOURCE
#include "enc.h"
#include "net.h"
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct enc {
    uint32_t win, frame;
    pthread_t th;
    pthread_mutex_t m;
    pthread_cond_t c;
    bool full, quit, key, half, ctx_half;
    AVFrame *f;             // handed over when full
    int w, h, bitrate, who;
    uint32_t input, at;
    AVCodecContext *ctx;
    int64_t pts;
};

static AVCodecContext *open_ctx(const AVFrame *f, int bitrate, bool half) {
    const AVCodec *codec = avcodec_find_encoder_by_name("hevc_nvenc");
    AVCodecContext *c = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!c) return NULL;
    c->width = f->width;
    c->height = f->height;
    c->pix_fmt = f->format;
    c->time_base = (AVRational){1, 60};
    c->framerate = (AVRational){60, 1};
    c->gop_size = -1;
    c->max_b_frames = 0;
    c->rc_max_rate = bitrate;
    c->rc_buffer_size = bitrate / 12;
    c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    AVDictionary *o = NULL;
    av_dict_set(&o, "preset", "p3", 0);
    av_dict_set(&o, "tune", "ull", 0);
    av_dict_set(&o, "rgb_mode", half ? "yuv420" : "yuv444", 0);       // full colour: 4:2:0 smears coloured text
    av_dict_set(&o, "profile", half ? "main" : "rext", 0);
    av_dict_set(&o, "rc", "vbr", 0);
    av_dict_set(&o, "cq", "17", 0);
    av_dict_set(&o, "spatial-aq", "1", 0);
    av_dict_set(&o, "delay", "0", 0);
    av_dict_set(&o, "zerolatency", "1", 0);
    av_dict_set(&o, "forced-idr", "1", 0);
    int r = avcodec_open2(c, codec, &o);
    av_dict_free(&o);
    if (r < 0) {
        fprintf(stderr, "anywin: can't start the encoder: %s\n", av_err2str(r));
        avcodec_free_context(&c);
    }
    return c;
}

static void encode(struct enc *e, int who, AVFrame *f, int w, int h, int bitrate, bool key, uint32_t input, uint32_t at, bool half) {
    if (e->ctx && (e->ctx->width != f->width || e->ctx->height != f->height || e->ctx->pix_fmt != f->format || e->ctx_half != half)) {
        avcodec_send_frame(e->ctx, NULL);
        avcodec_free_context(&e->ctx);
    }
    if (!e->ctx) { e->ctx = open_ctx(f, bitrate, half); e->ctx_half = half; key = true; }
    if (!e->ctx) return;
    // Each change costs a whole picture, so go up in big steps only.
    if (bitrate < e->ctx->rc_max_rate * 7 / 8 || bitrate > e->ctx->rc_max_rate * 3 / 2) {
        e->ctx->rc_max_rate = bitrate;
        e->ctx->rc_buffer_size = bitrate / 12;
    }
    f->pts = e->pts++;
    f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (avcodec_send_frame(e->ctx, f) < 0) { avcodec_free_context(&e->ctx); return; }
    AVPacket *p = av_packet_alloc();
    while (avcodec_receive_packet(e->ctx, p) == 0) {
        Buf b = {0};
        buf8(&b, half ? 2 : 0);
        buf8(&b, !!(p->flags & AV_PKT_FLAG_KEY));
        buf16(&b, w); buf16(&b, h); buf16(&b, f->width); buf16(&b, f->height);
        buf32(&b, at);
        buf32(&b, input);
        buf_add(&b, p->data, p->size);
        net_frame(who, e->win, e->frame++, b.p, b.len);
        free(b.p);
        av_packet_unref(p);
    }
    av_packet_free(&p);
}

static void *run(void *arg) {
    struct enc *e = arg;
    pthread_mutex_lock(&e->m);
    for (;;) {
        while (!e->full && !e->quit) pthread_cond_wait(&e->c, &e->m);
        if (e->quit) break;
        AVFrame *f = e->f;
        int w = e->w, h = e->h, br = e->bitrate, who = e->who;
        bool key = e->key, half = e->half;
        uint32_t input = e->input, at = e->at;
        pthread_mutex_unlock(&e->m);
        encode(e, who, f, w, h, br, key, input, at, half);
        pthread_mutex_lock(&e->m);
        e->full = false;
    }
    pthread_mutex_unlock(&e->m);
    avcodec_free_context(&e->ctx);
    av_frame_free(&e->f);
    free(e);
    return NULL;
}

struct enc *enc_create(uint32_t win) {
    struct enc *e = calloc(1, sizeof *e);
    e->win = win;
    e->frame = now_ms();        // a window that comes back never reuses a number
    pthread_mutex_init(&e->m, NULL);
    pthread_cond_init(&e->c, NULL);
    pthread_create(&e->th, NULL, run, e);
    pthread_detach(e->th);
    return e;
}

void enc_destroy(struct enc *e) {
    if (!e) return;
    pthread_mutex_lock(&e->m);
    e->quit = true;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}

bool enc_ready(struct enc *e) {
    pthread_mutex_lock(&e->m);
    bool r = !e->full;
    pthread_mutex_unlock(&e->m);
    return r;
}

void enc_submit(struct enc *e, int who, const uint8_t *px, int stride, int fmt, int w, int h, int pw, int ph, bool key, int bitrate, uint32_t input, bool half) {
    // enc_ready said yes, so the thread is not touching e->f.
    if (!e->f || e->f->width != pw || e->f->height != ph || e->f->format != fmt) {
        av_frame_free(&e->f);
        e->f = av_frame_alloc();
        e->f->width = pw; e->f->height = ph; e->f->format = fmt;
        if (av_frame_get_buffer(e->f, 0) < 0) { av_frame_free(&e->f); return; }
    }
    av_frame_make_writable(e->f);
    for (int y = 0; y < ph; y++) memcpy(e->f->data[0] + (size_t)y * e->f->linesize[0], px + (size_t)y * stride, pw * 4);
    pthread_mutex_lock(&e->m);
    e->who = who; e->w = w; e->h = h; e->bitrate = bitrate; e->key = key; e->half = half; e->input = input; e->at = now_ms();
    e->full = true;
    pthread_cond_signal(&e->c);
    pthread_mutex_unlock(&e->m);
}
