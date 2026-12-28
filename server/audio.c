// Apps play into a silent sink of their own, "anywin". What arrives there is sent to the viewer as Opus.
// Each packet repeats the two frames before it, so a lost one costs neither a gap nor a round trip.
#include "audio.h"
#include "net.h"
#include <math.h>
#include <opus/opus.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SINK "anywin"
#define FRAME 480           // 10 ms
#define TAIL 300            // frames of silence still sent after a sound
#define MAXLEN 360

static OpusEncoder *enc;
static pa_mainloop *ml;
static _Atomic uint32_t module = PA_INVALID_INDEX;
static bool failed;
static _Atomic int listener = -1;
void audio_to(int who) { listener = who; }

static struct { uint32_t seq; int len; uint8_t d[MAXLEN]; } hist[3];
static uint32_t seq;

static void frame(const float *s) {
    static int quiet = TAIL;
    static int was = -1;
    int who = listener;
    uint32_t n = seq++;
    bool loud = false;
    for (int i = 0; i < FRAME * 2 && !loud; i++) loud = fabsf(s[i]) > 1e-5f;
    quiet = loud ? 0 : quiet < TAIL ? quiet + 1 : TAIL;
    if (!net_up(who)) { was = -1; return; }
    if (was != who) { was = who; hist[0].len = hist[1].len = hist[2].len = 0; }
    if (quiet == TAIL) return;
    int len = opus_encode_float(enc, s, FRAME, hist[n % 3].d, MAXLEN);
    hist[n % 3].seq = n;
    hist[n % 3].len = len > 0 ? len : 0;
    if (len <= 0) return;

    uint8_t p[5 + 3 * (2 + MAXLEN)];
    size_t at = 5;
    memcpy(p, &n, 4);
    p[4] = 0;
    for (uint32_t k = 0; k < 3; k++) {          // newest first
        uint32_t want = n - k;
        if (hist[want % 3].seq != want || !hist[want % 3].len) break;
        uint16_t l = hist[want % 3].len;
        memcpy(p + at, &l, 2);
        memcpy(p + at + 2, hist[want % 3].d, l);
        at += 2 + l;
        p[4]++;
    }
    net_audio(who, p, at);
}

static void on_read(pa_stream *st, size_t nbytes, void *u) {
    static float acc[FRAME * 2];
    static size_t have;
    (void)nbytes; (void)u;
    const void *d;
    size_t n;
    while (pa_stream_readable_size(st) > 0) {
        if (pa_stream_peek(st, &d, &n) < 0 || !n) return;
        const float *s = d;                     // NULL for a hole
        for (size_t i = 0; i < n / sizeof(float); i++) {
            acc[have++] = s ? s[i] : 0;
            if (have == FRAME * 2) { frame(acc); have = 0; }
        }
        pa_stream_drop(st);
    }
}

static void on_stream_state(pa_stream *st, void *u) {
    (void)u;
    pa_stream_state_t s = pa_stream_get_state(st);
    if (s == PA_STREAM_READY) fprintf(stderr, "anywin: sound ready\n");
    if (s == PA_STREAM_FAILED || s == PA_STREAM_TERMINATED) failed = true;
}

static void on_loaded(pa_context *c, uint32_t idx, void *u) {
    (void)u;
    if (idx == PA_INVALID_INDEX) { failed = true; return; }
    module = idx;
    pa_sample_spec spec = {.format = PA_SAMPLE_FLOAT32NE, .rate = 48000, .channels = 2};
    pa_buffer_attr attr = {.maxlength = -1, .fragsize = FRAME * 2 * sizeof(float), .tlength = -1, .prebuf = -1, .minreq = -1};
    pa_stream *st = pa_stream_new(c, "to the viewer", &spec, NULL);
    if (!st) { failed = true; return; }
    pa_stream_set_state_callback(st, on_stream_state, NULL);
    pa_stream_set_read_callback(st, on_read, NULL);
    if (pa_stream_connect_record(st, SINK ".monitor", &attr, PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE) < 0) failed = true;
}

static void on_module(pa_context *c, const pa_module_info *i, int eol, void *u) {
    (void)u;
    if (!eol) {                                 // one left by a server that was killed
        if (i->argument && strstr(i->argument, "sink_name=" SINK " "))
            pa_operation_unref(pa_context_unload_module(c, i->index, NULL, NULL));
        return;
    }
    pa_operation_unref(pa_context_load_module(c, "module-null-sink",
        "sink_name=" SINK " rate=48000 channels=2 channel_map=front-left,front-right "
        "sink_properties='device.description=AnyWin priority.session=0 priority.driver=0'", on_loaded, NULL));
}

static void on_state(pa_context *c, void *u) {
    (void)u;
    pa_context_state_t s = pa_context_get_state(c);
    if (s == PA_CONTEXT_READY) pa_operation_unref(pa_context_get_module_info_list(c, on_module, NULL));
    if (s == PA_CONTEXT_FAILED || s == PA_CONTEXT_TERMINATED) failed = true;
}

static void *run(void *arg) {
    (void)arg;
    bool told = false;
    for (;; sleep(2)) {                         // the sound server may restart
        failed = false;
        ml = pa_mainloop_new();
        pa_context *c = pa_context_new(pa_mainloop_get_api(ml), "anywin");
        pa_context_set_state_callback(c, on_state, NULL);
        if (pa_context_connect(c, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0) failed = true;
        while (!failed && pa_mainloop_iterate(ml, 1, NULL) >= 0) ;
        if (module != PA_INVALID_INDEX || !told) fprintf(stderr, "anywin: no sound: %s; trying again\n", pa_strerror(pa_context_errno(c)));
        told = true;
        module = PA_INVALID_INDEX;
        pa_context_set_state_callback(c, NULL, NULL);
        pa_context_disconnect(c);
        pa_context_unref(c);
        pa_mainloop_free(ml);
    }
    return NULL;
}

void audio_start(void) {
    setenv("PULSE_SINK", SINK, 1);              // PulseAudio apps
    setenv("PIPEWIRE_NODE", SINK, 1);           // PipeWire and ALSA apps
    int err;
    enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (!enc) { fprintf(stderr, "anywin: no sound: %s\n", opus_strerror(err)); return; }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(160000));
    pthread_t th;
    pthread_create(&th, NULL, run, NULL);
    pthread_detach(th);
}

void audio_stop(void) {
    char cmd[80];
    if (module == PA_INVALID_INDEX) return;
    snprintf(cmd, sizeof cmd, "timeout 2 pactl unload-module %u", module);
    if (system(cmd)) fprintf(stderr, "anywin: the sink stays behind\n");
}
