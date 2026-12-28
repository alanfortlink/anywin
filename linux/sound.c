#include "sound.h"
#include "link.h"
#include <glib.h>
#include <opus.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <string.h>

enum { FRAME = 480, RING = 1 << 15, LEAST = 1920, MOST = 9600 };        // frames at 48 kHz: buffer 40 to 200 ms

struct Sound {
    OpusDecoder *dec;
    uint32_t next;
    bool begun;
    pthread_mutex_t lock;
    float ring[RING * 2];
    size_t head, count, want, low;
    bool playing;
    double pushed, watched, output;
    pa_stream *st;
};
static pa_threaded_mainloop *ml;
static pa_context *ctx;

static void on_write(pa_stream *st, size_t bytes, void *me) {
    Sound *s = me;
    void *d;
    if (pa_stream_begin_write(st, &d, &bytes) < 0 || !d) return;
    size_t n = bytes / 8;
    float *f = d;
    pthread_mutex_lock(&s->lock);
    if (!s->playing && s->count >= s->want) { s->playing = true; s->low = RING; s->watched = now_ms(); }
    size_t have = s->playing ? MIN(n, s->count) : 0;
    for (size_t i = 0; i < have; i++) { size_t k = (s->head + i) % RING * 2; f[i * 2] = s->ring[k]; f[i * 2 + 1] = s->ring[k + 1]; }
    memset(f + have * 2, 0, (n - have) * 8);
    s->head = (s->head + have) % RING;
    s->count -= have;
    if (s->playing && have < n) {               // ran dry: collect more this time, unless it just ended
        s->playing = false;
        if (now_ms() - s->pushed < 300) s->want = MIN(s->want + FRAME * 2, (size_t)MOST);
    }
    if (s->playing) {
        s->low = MIN(s->low, s->count);
        if (now_ms() - s->watched > 3000) {     // more than was ever needed is only delay
            if (s->low > LEAST) { s->head = (s->head + FRAME) % RING; s->count -= FRAME; s->want = MAX(s->want - FRAME / 2, (size_t)LEAST); }
            s->low = RING;
            s->watched = now_ms();
        }
    }
    pthread_mutex_unlock(&s->lock);
    pa_stream_write(st, d, n * 8, NULL, 0, PA_SEEK_RELATIVE);
    pa_usec_t us;
    int neg;
    if (pa_stream_get_latency(st, &us, &neg) == 0 && !neg) s->output = us / 1e3;
}
static void on_state(pa_context *c, void *u) {
    (void)u;
    pa_context_state_t s = pa_context_get_state(c);
    if (s == PA_CONTEXT_FAILED) fprintf(stderr, "anywin: no sound: %s\n", pa_strerror(pa_context_errno(c)));
    pa_threaded_mainloop_signal(ml, 0);
}
static void open_stream(Sound *s) {
    if (!ml) {
        ml = pa_threaded_mainloop_new();
        ctx = pa_context_new(pa_threaded_mainloop_get_api(ml), "AnyWin");
        pa_context_set_state_callback(ctx, on_state, NULL);
        pa_context_connect(ctx, NULL, PA_CONTEXT_NOFLAGS, NULL);
        pa_threaded_mainloop_start(ml);
    }
    pa_threaded_mainloop_lock(ml);
    if (pa_context_get_state(ctx) == PA_CONTEXT_READY && (!s->st || !PA_STREAM_IS_GOOD(pa_stream_get_state(s->st)))) {
        if (s->st) pa_stream_unref(s->st);
        pa_sample_spec spec = {.format = PA_SAMPLE_FLOAT32NE, .rate = 48000, .channels = 2};
        pa_buffer_attr attr = {.maxlength = -1, .tlength = 960 * 8, .prebuf = 0, .minreq = 240 * 8, .fragsize = -1};
        s->st = pa_stream_new(ctx, "AnyWin", &spec, NULL);
        pa_stream_set_write_callback(s->st, on_write, s);
        pa_stream_connect_playback(s->st, NULL, &attr, PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE | PA_STREAM_INTERPOLATE_TIMING, NULL, NULL);
    }
    pa_threaded_mainloop_unlock(ml);
}

Sound *sound_new(void) {
    Sound *s = g_new0(Sound, 1);
    int e;
    s->dec = opus_decoder_create(48000, 2, &e);
    s->want = 5760;
    pthread_mutex_init(&s->lock, NULL);
    return s;
}
void sound_reset(Sound *s) { s->begun = false; opus_decoder_ctl(s->dec, OPUS_RESET_STATE); }

static void push(Sound *s, const float *f) {
    pthread_mutex_lock(&s->lock);
    if (s->count + FRAME <= RING) {
        for (size_t i = 0; i < FRAME; i++) { size_t k = (s->head + s->count + i) % RING * 2; s->ring[k] = f[i * 2]; s->ring[k + 1] = f[i * 2 + 1]; }
        s->count += FRAME;
    }
    s->pushed = now_ms();
    pthread_mutex_unlock(&s->lock);
}
void sound_got(Sound *s, const uint8_t *d, size_t n) {
    struct { const uint8_t *d; int n; } f[3];
    if (n < 5 || d[4] > 3) return;
    uint32_t newest;
    memcpy(&newest, d, 4);
    int count = 0;
    size_t at = 5;
    for (int k = 0; k < d[4]; k++) {
        uint16_t l;
        if (at + 2 > n) break;
        memcpy(&l, d + at, 2);
        if (!l || at + 2 + l > n) break;
        f[count].d = d + at + 2; f[count++].n = l;
        at += 2 + l;
    }
    if (!s->st || !PA_STREAM_IS_GOOD(pa_stream_get_state(s->st))) open_stream(s);
    float pcm[FRAME * 2];
    for (int k = count - 1; k >= 0; k--) {
        uint32_t seq = newest - k;
        int32_t gap = s->begun ? (int32_t)(seq - s->next) : 0;
        if (gap < 0 && gap > -500) continue;                    // had it already
        for (; gap > 0 && gap < 20; gap--) if (opus_decode_float(s->dec, NULL, 0, pcm, FRAME, 0) == FRAME) push(s, pcm);     // lost for good
        s->next = seq + 1;
        s->begun = true;
        if (opus_decode_float(s->dec, f[k].d, f[k].n, pcm, FRAME, 0) == FRAME) push(s, pcm);
    }
}
double sound_delay(Sound *s) {
    pthread_mutex_lock(&s->lock);
    double d = s->playing && now_ms() - s->pushed < 300 ? s->count / 48.0 + s->output : 0;
    pthread_mutex_unlock(&s->lock);
    return d;
}
