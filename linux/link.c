#include "link.h"
#include <arpa/inet.h>
#include <glib.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { K_HELLO, K_REL, K_ACK, K_NACK, K_PING, K_FEEDBACK, K_VIDEO, K_BYE, K_AUDIO };
enum { FRAG = 1180, HEAD = 13, VHEAD = 40, WINDOW = 1024, PAD = 64 };

struct out { size_t n; int sends; double at; bool acked; uint8_t d[HEAD + 4 + FRAG]; };
struct in { size_t n; uint8_t d[FRAG]; bool have; };
struct asmb {                       // a picture on its way in
    uint32_t base, frame;
    int nd, np, count;
    size_t len;
    uint8_t *data, *have, **parity;
    double at;
    bool done;
};
struct win { bool begun; uint32_t next; GHashTable *asmb; double asked, stuck; };
struct miss { double since, asked; };

struct Link {
    struct link_handler h;
    void *me;
    uint64_t device, token;
    uint32_t sess;
    int sock;
    pthread_mutex_t lock;           // for what link_send touches
    bool up, stopped, running;
    double heard, rtt;
    struct out *out[WINDOW];
    uint32_t out_next, out_una;
    GByteArray *pending;
    // the thread's own
    struct in *in;
    uint32_t in_next;
    GByteArray *stream;
    bool ack_due, have_highest;
    GHashTable *wins, *missing;
    uint32_t highest;
    int got, lost;
    struct { double at, low; } delays[15];
    int ndelays;
    double queue, pinged, reported;
};

double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
void picture_free(struct picture *p) { g_free(p->d); g_free(p); }
static uint16_t g16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static void asmb_free(void *p) {
    struct asmb *a = p;
    for (int i = 0; i < a->np; i++) g_free(a->parity[i]);
    g_free(a->parity); g_free(a->data); g_free(a->have); g_free(a);
}
static void win_free(void *p) { struct win *w = p; g_hash_table_destroy(w->asmb); g_free(w); }

Link *link_new(const struct link_handler *h, void *me, uint64_t device) {
    Link *l = g_new0(Link, 1);
    l->h = *h; l->me = me; l->device = device; l->sock = -1;
    pthread_mutex_init(&l->lock, NULL);
    l->pending = g_byte_array_new();
    l->stream = g_byte_array_new();
    l->in = g_new0(struct in, WINDOW);
    l->wins = g_hash_table_new_full(NULL, NULL, NULL, win_free);
    l->missing = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    return l;
}
int link_rtt(Link *l) { return l->rtt; }

static size_t head(Link *l, uint8_t *d, uint8_t kind) { memcpy(d, &l->token, 8); p32(d + 8, l->sess); d[12] = kind; return HEAD; }
static void put(Link *l, const void *d, size_t n) { if (l->sock >= 0) (void)!send(l->sock, d, n, 0); }

static void reset(Link *l) {
    for (int i = 0; i < WINDOW; i++) { g_clear_pointer(&l->out[i], g_free); l->in[i].have = false; }
    l->out_next = l->out_una = l->in_next = 0;
    g_byte_array_set_size(l->pending, 0);
    g_byte_array_set_size(l->stream, 0);
    g_hash_table_remove_all(l->wins);
    g_hash_table_remove_all(l->missing);
    l->ack_due = l->have_highest = false;
    l->got = l->lost = l->ndelays = 0;
}

// ---------- reliable messages ----------

static void resend(Link *l, struct out *o) { put(l, o->d, o->n); o->sends++; o->at = now_ms(); }
static void fill(Link *l) {                 // locked
    size_t at = 0;
    while (at < l->pending->len && l->out_next - l->out_una < WINDOW) {
        size_t n = MIN(l->pending->len - at, (size_t)FRAG);
        struct out *o = g_new0(struct out, 1);
        head(l, o->d, K_REL);
        p32(o->d + HEAD, l->out_next);
        memcpy(o->d + HEAD + 4, l->pending->data + at, n);
        o->n = HEAD + 4 + n;
        at += n;
        l->out[l->out_next++ % WINDOW] = o;
        resend(l, o);
    }
    if (at) g_byte_array_remove_range(l->pending, 0, at);
}
void link_send(Link *l, char type, const void *d, size_t n) {
    pthread_mutex_lock(&l->lock);
    if (l->up) {
        uint8_t h[5];
        p32(h, n);
        h[4] = type;
        g_byte_array_append(l->pending, h, 5);
        if (n) g_byte_array_append(l->pending, d, n);
        fill(l);
    }
    pthread_mutex_unlock(&l->lock);
}
static void got_ack(Link *l, const uint8_t *b, size_t n) {
    if (n < 12) return;
    uint32_t cum = g32(b);
    uint64_t bits;
    memcpy(&bits, b + 4, 8);
    pthread_mutex_lock(&l->lock);
    if (cum - l->out_una <= l->out_next - l->out_una) {
        while (l->out_una != cum) g_clear_pointer(&l->out[l->out_una++ % WINDOW], g_free);
        int top = bits ? 63 - __builtin_clzll(bits) : -1;
        double now = now_ms();
        for (int k = -1; k <= top; k++) {
            uint32_t s = cum + k + 1;
            struct out *o = s - l->out_una < l->out_next - l->out_una ? l->out[s % WINDOW] : NULL;
            if (!o) continue;
            if (k >= 0 && bits >> k & 1) o->acked = true;
            else if (k < top && !o->acked && now - o->at > (o->sends > 1 ? l->rtt : 15)) resend(l, o);
        }
        fill(l);
    }
    pthread_mutex_unlock(&l->lock);
}
static void got_rel(Link *l, const uint8_t *b, size_t n) {
    if (n < 4) return;
    uint32_t seq = g32(b);
    l->ack_due = true;
    if (seq - l->in_next >= WINDOW) return;
    struct in *i = &l->in[seq % WINDOW];
    if (!i->have) { i->have = true; i->n = MIN(n - 4, (size_t)FRAG); memcpy(i->d, b + 4, i->n); }
    while ((i = &l->in[l->in_next % WINDOW])->have) { g_byte_array_append(l->stream, i->d, i->n); i->have = false; l->in_next++; }
    size_t off = 0;
    while (l->stream->len - off >= 5) {
        const uint8_t *p = l->stream->data + off;
        size_t len = g32(p);
        if (l->stream->len - off < 5 + len) break;
        l->h.message(l->me, p[4], p + 5, len);
        off += 5 + len;
    }
    if (off) g_byte_array_remove_range(l->stream, 0, off);
}

// ---------- pictures ----------

// Rebuilds what one lost packet in a group took with it.
static bool repair(struct asmb *a, int g) {
    if (!a->parity[g]) return false;
    int hole = -1;
    for (int k = g; k < a->nd; k += a->np) if (!a->have[k]) { if (hole >= 0) return false; hole = k; }
    if (hole < 0) return false;
    uint8_t *x = a->data + (size_t)hole * FRAG;
    memcpy(x, a->parity[g], FRAG);
    for (int k = g; k < a->nd; k += a->np) {
        if (k == hole) continue;
        const uint8_t *y = a->data + (size_t)k * FRAG;
        for (int j = 0; j < FRAG; j++) x[j] ^= y[j];
    }
    a->have[hole] = 1;
    a->count++;
    return true;
}
static void unmiss(Link *l, struct asmb *a) { for (int k = 0; k < a->nd + a->np; k++) g_hash_table_remove(l->missing, GUINT_TO_POINTER(a->base + k)); }

static void got_video(Link *l, const uint8_t *b, size_t n) {
    uint32_t base = g32(b + 13), win = g32(b + 24), frame = g32(b + 28), sent = g32(b + 36);
    int idx = g16(b + 17), nd = g16(b + 19), np = g16(b + 21);
    bool again = b[23] & 1;
    size_t len = g32(b + 32);
    if (!nd || !np || idx >= nd + np || len > (size_t)nd * FRAG || len <= (size_t)(nd - 1) * FRAG || len < 18) return;
    double now = now_ms();
    uint32_t v = base + idx;
    if (!again) {
        l->got++;
        double d = now - sent;
        if (l->ndelays && now - l->delays[l->ndelays - 1].at < 1000) l->delays[l->ndelays - 1].low = MIN(l->delays[l->ndelays - 1].low, d);
        else {
            if (l->ndelays == 15) memmove(l->delays, l->delays + 1, sizeof l->delays[0] * --l->ndelays);
            l->delays[l->ndelays].at = now; l->delays[l->ndelays++].low = d;
        }
        double low = d;
        for (int i = 0; i < l->ndelays; i++) low = MIN(low, l->delays[i].low);
        l->queue = MAX(l->queue, d - low);
    }
    g_hash_table_remove(l->missing, GUINT_TO_POINTER(v));
    if (l->have_highest) {
        int32_t gap = v - l->highest;
        if (gap > 0) {
            if (gap > 1 && gap < 4000) {
                for (int k = 1; k < gap; k++) { struct miss *m = g_new0(struct miss, 1); m->since = now; g_hash_table_insert(l->missing, GUINT_TO_POINTER(l->highest + k), m); }
                l->lost += gap - 1;
            }
            l->highest = v;
        }
    } else { l->highest = v; l->have_highest = true; }

    struct win *w = g_hash_table_lookup(l->wins, GUINT_TO_POINTER(win));
    if (!w) {
        w = g_new0(struct win, 1);
        w->asmb = g_hash_table_new_full(NULL, NULL, NULL, asmb_free);
        g_hash_table_insert(l->wins, GUINT_TO_POINTER(win), w);
    }
    if (w->begun && (int32_t)(frame - w->next) < 0) return;
    struct asmb *a = g_hash_table_lookup(w->asmb, GUINT_TO_POINTER(frame));
    if (!a) {
        a = g_new0(struct asmb, 1);
        *a = (struct asmb){.base = base, .frame = frame, .nd = nd, .np = np, .len = len, .data = g_malloc0((size_t)nd * FRAG + PAD), .have = g_malloc0(nd), .parity = g_new0(uint8_t *, np)};
        g_hash_table_insert(w->asmb, GUINT_TO_POINTER(frame), a);
    }
    if (a->done || a->nd != nd || a->np != np) return;
    a->at = now;
    b += VHEAD; n -= VHEAD;
    if (n > FRAG) return;
    if (idx < nd) {
        if (a->have[idx]) return;
        a->have[idx] = 1;
        a->count++;
        memcpy(a->data + (size_t)idx * FRAG, b, n);
        if (a->count < nd) repair(a, idx % np);
    } else if (n == FRAG && a->count < nd && !a->parity[idx - nd]) {
        a->parity[idx - nd] = g_memdup2(b, FRAG);
        repair(a, idx - nd);
    }
    if (a->count < nd) return;
    a->done = true;
    unmiss(l, a);
    if (a->data[1] == 1) {                      // stands on its own: skip whatever is before it
        w->next = frame;
        w->begun = true;
        GHashTableIter it;
        void *o;
        g_hash_table_iter_init(&it, w->asmb);
        while (g_hash_table_iter_next(&it, NULL, &o)) if ((int32_t)(((struct asmb *)o)->frame - frame) < 0) { unmiss(l, o); g_hash_table_iter_remove(&it); }
    }
    while (w->begun && (a = g_hash_table_lookup(w->asmb, GUINT_TO_POINTER(w->next))) && a->done) {
        const uint8_t *h = a->data;
        struct picture *p = g_new0(struct picture, 1);
        *p = (struct picture){.win = win, .type = h[0], .key = h[1] == 1, .w = g16(h + 2), .h = g16(h + 4), .pw = g16(h + 6), .ph = g16(h + 8), .input = g32(h + 14), .n = a->len - 18};
        p->d = g_malloc(p->n + PAD);
        memcpy(p->d, h + 18, p->n);
        memset(p->d + p->n, 0, PAD);
        g_hash_table_remove(w->asmb, GUINT_TO_POINTER(w->next));
        w->next++;
        w->stuck = 0;
        l->h.picture(l->me, p);
    }
}

// ---------- the thread ----------

static void tick(Link *l, double now) {
    double rtt = l->rtt ? l->rtt : 200;
    GHashTableIter it;
    void *k, *v;
    g_hash_table_iter_init(&it, l->wins);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        struct win *w = v;
        GHashTableIter j;
        void *o;
        g_hash_table_iter_init(&j, w->asmb);
        while (g_hash_table_iter_next(&j, NULL, &o)) {
            struct asmb *a = o;
            if (a->done || now - a->at <= 30) continue;             // its tail never came
            for (int i = 0; i < a->nd; i++) if (!a->have[i] && !g_hash_table_contains(l->missing, GUINT_TO_POINTER(a->base + i))) {
                struct miss *m = g_new0(struct miss, 1);
                m->since = now - 20;
                g_hash_table_insert(l->missing, GUINT_TO_POINTER(a->base + i), m);
            }
        }
        if (!g_hash_table_size(w->asmb)) continue;
        if (!w->stuck) w->stuck = now;
        if (now - w->stuck > rtt * 3 + 300 && now - w->asked > rtt * 2 + 300) { uint32_t id = GPOINTER_TO_UINT(k); w->asked = now; link_send(l, 'K', &id, 4); }
    }
    uint8_t d[HEAD + 4 * 250];
    size_t n = head(l, d, K_NACK);
    pthread_mutex_lock(&l->lock);
    g_hash_table_iter_init(&it, l->missing);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        struct miss *m = v;
        if (now - m->since > 1500) { g_hash_table_iter_remove(&it); continue; }
        if (now - m->since <= 8 || (m->asked && now - m->asked <= rtt * 1.2 + 20)) continue;
        m->asked = now;
        p32(d + n, GPOINTER_TO_UINT(k));
        if ((n += 4) == sizeof d) { put(l, d, n); n = HEAD; }
    }
    if (n > HEAD) put(l, d, n);
    if (l->ack_due) {
        l->ack_due = false;
        uint64_t bits = 0;
        for (int i = 0; i < 64; i++) if (l->in[(l->in_next + 1 + i) % WINDOW].have) bits |= 1ull << i;
        n = head(l, d, K_ACK);
        p32(d + n, l->in_next);
        memcpy(d + n + 4, &bits, 8);
        put(l, d, n + 12);
    }
    for (uint32_t s = l->out_una; s != l->out_next; s++) {
        struct out *o = l->out[s % WINDOW];
        // Small ones go out twice, 12 ms apart, so a lost key press costs no round trip.
        double wait = o->sends == 1 && o->n < 300 ? 12 : (rtt * 1.5 + 30) * (o->sends > 3 ? 2 : 1);
        if (!o->acked && now - o->at > wait) resend(l, o);
    }
    if (now - l->pinged > 400) {
        l->pinged = now;
        n = head(l, d, K_PING);
        memcpy(d + n, &now, 8);
        put(l, d, n + 8);
    }
    if (now - l->reported > 100) {
        l->reported = now;
        n = head(l, d, K_FEEDBACK);
        int x[4] = {l->lost, l->got, l->queue, rtt};
        for (int i = 0; i < 4; i++) { uint16_t y = CLAMP(x[i], 0, 65535); memcpy(d + n, &y, 2); n += 2; }
        put(l, d, n);
        l->got = l->lost = 0;
        l->queue = 0;
    }
    pthread_mutex_unlock(&l->lock);
}

// False if another one of us took over.
static bool got(Link *l, const uint8_t *b, size_t n) {
    uint64_t t;
    memcpy(&t, b, 8);
    if (t != l->token || g32(b + 8) != l->sess) return true;
    uint8_t kind = b[12];
    l->heard = now_ms();
    if (kind == K_HELLO) {
        if (!l->up) { pthread_mutex_lock(&l->lock); l->up = true; pthread_mutex_unlock(&l->lock); l->h.up(l->me); }
    } else if (kind == K_ACK) got_ack(l, b + HEAD, n - HEAD);
    else if (kind == K_PING && n >= HEAD + 8) {
        double at;
        memcpy(&at, b + HEAD, 8);
        double rtt = l->heard - at;
        if (rtt >= 0 && rtt < 10000) l->rtt = l->rtt ? l->rtt * 0.8 + rtt * 0.2 : rtt;
    } else if (kind == K_BYE) {
        pthread_mutex_lock(&l->lock); l->up = false; l->stopped = true; pthread_mutex_unlock(&l->lock);
        l->h.taken(l->me);
        return false;
    } else if (l->up && kind == K_REL) got_rel(l, b + HEAD, n - HEAD);
    else if (l->up && kind == K_AUDIO) l->h.sound(l->me, b + HEAD, n - HEAD);
    else if (kind == K_VIDEO && n > VHEAD) got_video(l, b, n);
    return true;
}

static bool open_socket(Link *l, const char *addr, int port) {
    if (l->sock >= 0) close(l->sock);
    l->sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, addr, &a.sin_addr) != 1) return false;
    int big = 4 << 20;
    struct timeval tv = {.tv_usec = 4000};
    setsockopt(l->sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    setsockopt(l->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return connect(l->sock, (struct sockaddr *)&a, sizeof a) == 0;
}

// One connection, until it is lost. False if the server never answered.
static bool session(Link *l) {
    uint8_t b[2048];
    double began = now_ms(), asked = 0;
    pthread_mutex_lock(&l->lock);
    (void)!getrandom(&l->sess, 4, 0);
    reset(l);
    pthread_mutex_unlock(&l->lock);
    while (!l->stopped) {
        ssize_t n = recv(l->sock, b, sizeof b, 0);
        for (int i = 0; n > 0 && i < 500; i++) {
            if (n >= HEAD && !got(l, b, n)) return true;
            n = recv(l->sock, b, sizeof b, MSG_DONTWAIT);
        }
        double now = now_ms();
        if (!l->up) {
            if (now - began > 1200) return false;
            if (now - asked > 300) {
                asked = now;
                uint8_t d[HEAD + 8];
                head(l, d, K_HELLO);
                memcpy(d + HEAD, &l->device, 8);
                put(l, d, sizeof d);
            }
            if (n < 0) usleep(1000);            // the socket can fail at once, such as without network
            continue;
        }
        if (now - l->heard > 3500) {
            pthread_mutex_lock(&l->lock); l->up = false; pthread_mutex_unlock(&l->lock);
            l->h.down(l->me);
            return true;
        }
        tick(l, now);
    }
    return true;
}
static void *run(void *arg) {
    Link *l = arg;
    bool fresh = false;
    for (;;) {
        pthread_mutex_lock(&l->lock);
        l->running = !l->stopped;
        pthread_mutex_unlock(&l->lock);
        if (!l->running) return NULL;
        char addr[64];
        int port;
        if (!l->h.find(l->me, fresh, addr, &port, &l->token) || !open_socket(l, addr, port)) { fresh = true; sleep(2); continue; }
        fresh = !session(l);                    // it didn't answer: ask over SSH next time
    }
}
void link_start(Link *l) {
    pthread_mutex_lock(&l->lock);
    bool go = !l->running;
    l->stopped = false;
    l->running = true;
    pthread_mutex_unlock(&l->lock);
    pthread_t t;
    if (go) { pthread_create(&t, NULL, run, l); pthread_detach(t); }
}
void link_stop(Link *l) {
    pthread_mutex_lock(&l->lock);
    l->stopped = true;
    if (l->up) { uint8_t d[HEAD]; head(l, d, K_BYE); put(l, d, HEAD); }
    pthread_mutex_unlock(&l->lock);
}
