#include "decode.h"
#include <drm_fourcc.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <stdio.h>
#include <zlib.h>

struct Decoder { AVCodecContext *c; AVFrame *f; bool hw; };

static AVBufferRef *card;           // NULL: the processor does it
static bool full;                   // the card can do 4:4:4
static GdkDmabufFormats *formats;   // what GTK can show of it
static void look_for_card(void) {
    static gsize once;
    if (!g_once_init_enter(&once)) return;
    if (!g_getenv("ANYWIN_SOFTWARE") && av_hwdevice_ctx_create(&card, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0) == 0) {
        VADisplay dpy = ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)card->data)->hwctx)->display;
        int n = vaMaxNumProfiles(dpy);
        VAProfile *p = g_new0(VAProfile, n);
        bool some = false;
        if (vaQueryConfigProfiles(dpy, p, &n) == VA_STATUS_SUCCESS) for (int i = 0; i < n; i++) { some |= p[i] == VAProfileHEVCMain; full |= p[i] == VAProfileHEVCMain444; }
        g_free(p);
        if (!some) av_buffer_unref(&card);
    } else card = NULL;
    formats = gdk_display_get_dmabuf_formats(gdk_display_get_default());        // GTK wants this asked on the main thread first
    fprintf(stderr, "anywin: decoding on the %s\n", card ? full ? "graphics card, full colour" : "graphics card" : "processor");
    g_once_init_leave(&once, 1);
}
static _Atomic bool useless;        // it decodes, but GTK can't show that
bool decoder_wants_half(void) { look_for_card(); return card && !full && !useless; }

static enum AVPixelFormat choose(AVCodecContext *c, const enum AVPixelFormat *f) {
    const enum AVPixelFormat *all = f;
    if (c->hw_device_ctx) for (; *f != AV_PIX_FMT_NONE; f++) if (*f == AV_PIX_FMT_VAAPI) return *f;
    return avcodec_default_get_format(c, all);
}
static void open_it(Decoder *d) {
    avcodec_free_context(&d->c);
    d->c = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_HEVC));
    d->c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->c->get_format = choose;
    if (d->hw) { d->c->hw_device_ctx = av_buffer_ref(card); d->c->extra_hw_frames = 6; }
    else { d->c->thread_type = FF_THREAD_SLICE; d->c->thread_count = 4; }
    avcodec_open2(d->c, NULL, NULL);
}
Decoder *decoder_new(void) {
    look_for_card();
    Decoder *d = g_new0(Decoder, 1);
    d->f = av_frame_alloc();
    d->hw = card && !useless;
    open_it(d);
    return d;
}
void decoder_free(Decoder *d) {
    if (!d) return;
    avcodec_free_context(&d->c);
    av_frame_free(&d->f);
    g_free(d);
}

static GdkColorState *colours(const AVFrame *f) {
    GdkCicpParams *p = gdk_cicp_params_new();
    gdk_cicp_params_set_color_primaries(p, 1);
    gdk_cicp_params_set_transfer_function(p, 13);           // screens are sRGB, whatever the stream says
    gdk_cicp_params_set_matrix_coefficients(p, f->colorspace == AVCOL_SPC_SMPTE170M ? 6 : 1);
    gdk_cicp_params_set_range(p, f->color_range == AVCOL_RANGE_JPEG ? GDK_CICP_RANGE_FULL : GDK_CICP_RANGE_NARROW);
    GdkColorState *s = gdk_cicp_params_build_color_state(p, NULL);
    g_object_unref(p);
    return s;
}
static void drop_frame(void *f) { AVFrame *x = f; av_frame_free(&x); }

static GdkTexture *from_card(AVFrame *f) {
    AVFrame *m = av_frame_alloc();
    m->format = AV_PIX_FMT_DRM_PRIME;
    if (av_hwframe_map(m, f, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT) < 0) { av_frame_free(&m); return NULL; }
    const AVDRMFrameDescriptor *x = (const void *)m->data[0];
    uint32_t kind = x->nb_layers == 3 ? DRM_FORMAT_YUV444 : x->nb_layers == 2 ? DRM_FORMAT_NV12 : x->layers[0].format;      // planes can come one by one
    if (!gdk_dmabuf_formats_contains(formats, kind, x->objects[0].format_modifier)) {
        fprintf(stderr, "anywin: GTK can't show the card's pictures (%.4s)\n", (char *)&kind);
        av_frame_free(&m);
        return NULL;
    }
    GdkDmabufTextureBuilder *b = gdk_dmabuf_texture_builder_new();
    gdk_dmabuf_texture_builder_set_display(b, gdk_display_get_default());
    gdk_dmabuf_texture_builder_set_width(b, f->width);
    gdk_dmabuf_texture_builder_set_height(b, f->height);
    gdk_dmabuf_texture_builder_set_fourcc(b, kind);
    gdk_dmabuf_texture_builder_set_modifier(b, x->objects[0].format_modifier);
    unsigned n = 0;
    for (int l = 0; l < x->nb_layers; l++) for (int i = 0; i < x->layers[l].nb_planes && n < 4; i++, n++) {
        const AVDRMPlaneDescriptor *p = &x->layers[l].planes[i];
        gdk_dmabuf_texture_builder_set_fd(b, n, x->objects[p->object_index].fd);
        gdk_dmabuf_texture_builder_set_offset(b, n, p->offset);
        gdk_dmabuf_texture_builder_set_stride(b, n, p->pitch);
    }
    gdk_dmabuf_texture_builder_set_n_planes(b, n);
    GdkColorState *s = colours(f);
    if (s) { gdk_dmabuf_texture_builder_set_color_state(b, s); gdk_color_state_unref(s); }
    // The mapping holds on to the decoder's surface.
    GError *e = NULL;
    GdkTexture *t = gdk_dmabuf_texture_builder_build(b, drop_frame, m, &e);
    if (!t) { fprintf(stderr, "anywin: GTK can't use the card's pictures: %s\n", e->message); g_error_free(e); av_frame_free(&m); }
    g_object_unref(b);
    return t;
}
static GdkTexture *from_memory(AVFrame *f) {
    int cw = f->width, ch = f->height;
    GdkMemoryFormat fmt;
    if (f->format == AV_PIX_FMT_YUV444P || f->format == AV_PIX_FMT_YUVJ444P) fmt = GDK_MEMORY_G8_B8_R8_444;
    else if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) { fmt = GDK_MEMORY_G8_B8_R8_420; cw = (cw + 1) / 2; ch = (ch + 1) / 2; }
    else return NULL;
    size_t y = (size_t)f->width * f->height, c = (size_t)cw * ch;
    uint8_t *d = g_malloc(y + 2 * c), *o = d;
    for (int i = 0; i < f->height; i++, o += f->width) memcpy(o, f->data[0] + (ptrdiff_t)i * f->linesize[0], f->width);
    for (int k = 1; k < 3; k++) for (int i = 0; i < ch; i++, o += cw) memcpy(o, f->data[k] + (ptrdiff_t)i * f->linesize[k], cw);
    GBytes *g = g_bytes_new_take(d, y + 2 * c);
    GdkMemoryTextureBuilder *b = gdk_memory_texture_builder_new();
    gdk_memory_texture_builder_set_bytes(b, g);
    gdk_memory_texture_builder_set_format(b, fmt);
    gdk_memory_texture_builder_set_width(b, f->width);
    gdk_memory_texture_builder_set_height(b, f->height);
    for (unsigned k = 0; k < 3; k++) {
        gdk_memory_texture_builder_set_offset(b, k, k ? y + (k - 1) * c : 0);
        gdk_memory_texture_builder_set_stride_for_plane(b, k, k ? cw : f->width);
    }
    GdkColorState *s = colours(f);
    if (s) { gdk_memory_texture_builder_set_color_state(b, s); gdk_color_state_unref(s); }
    GdkTexture *t = gdk_memory_texture_builder_build(b);
    g_object_unref(b);
    g_bytes_unref(g);
    return t;
}

GdkTexture *decoder_run(Decoder *d, struct picture *p) {
    AVPacket *k = av_packet_alloc();
    k->data = p->d;
    k->size = p->n;
    int r = avcodec_send_packet(d->c, k);
    av_packet_free(&k);
    GdkTexture *t = NULL;
    while (r >= 0 && avcodec_receive_frame(d->c, d->f) == 0) {
        g_clear_object(&t);
        if (d->f->format == AV_PIX_FMT_VAAPI) {
            t = from_card(d->f);
            if (!t) { av_frame_unref(d->f); d->hw = false; useless = true; open_it(d); return NULL; }       // the processor, from now on
        } else t = from_memory(d->f);
        av_frame_unref(d->f);
    }
    return t;
}
GdkTexture *popup_texture(struct picture *p) {
    uLongf n = (uLongf)p->pw * p->ph * 4;
    if (!n || n > 64u << 20) return NULL;
    uint8_t *d = g_malloc(n);
    if (uncompress(d, &n, p->d, p->n) != Z_OK || n != (uLongf)p->pw * p->ph * 4) { g_free(d); return NULL; }
    GBytes *b = g_bytes_new_take(d, n);
    GdkTexture *t = gdk_memory_texture_new(p->pw, p->ph, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED, b, p->pw * 4);
    g_bytes_unref(b);
    return t;
}
