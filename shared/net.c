// UDP link to the viewers, the same on Linux and macOS.
#define _GNU_SOURCE
#include "net.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { K_HELLO, K_REL, K_ACK, K_NACK, K_PING, K_FEEDBACK, K_VIDEO, K_BYE, K_AUDIO };
#define HEAD 13
#define VHEAD (HEAD + 27)
#define RING 16384          // pictures kept for resending, in packets (about 19 MB)
#define WINDOW 1024         // reliable packets in flight

#define RATE_MIN 2000000
#define RATE_MAX 80000000

static int sock = -1;
static uint64_t token;
static const struct net_handler *handler;

struct pkt { uint16_t len; uint8_t d[VHEAD + FRAG]; };
struct rel { uint32_t seq; uint16_t len; uint8_t sends; bool acked; uint32_t at; uint8_t d[HEAD + 4 + FRAG]; };
struct in { bool have; uint16_t len; uint8_t d[FRAG]; };

// One viewer. The lock is for what the pacer shares with the main thread.
static struct peer {
    uint32_t sess;
    uint64_t device;                // 0 for viewers from before there could be several
    bool up;
    struct sockaddr_in addr;
    uint32_t heard;
    int srtt;

    pthread_mutex_t lock;
    pthread_cond_t wake;
    struct pkt *ring;
    uint32_t vhead, vtail;          // next to fill, next to send
    int rate;
    uint64_t sent_bytes, last_bytes;
    uint32_t last, cut;             // feedback, and when the rate was last lowered

    struct rel out[WINDOW];
    uint32_t out_next, out_una;
    Buf pending;                    // reliable bytes not yet in packets
    struct in in[WINDOW];
    uint32_t in_next;
    Buf stream;                     // received bytes not yet a whole message
    bool ack_due;
} *peers[VIEWERS];

uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000ull + t.tv_nsec / 1000;
}
uint32_t now_ms(void) { return now_us() / 1000; }

void buf_add(Buf *b, const void *d, size_t n) {
    if (b->len + n > b->cap) {
        b->cap = (b->len + n) * 2 + 64;
        b->p = realloc(b->p, b->cap);
        if (!b->p) abort();
    }
    if (n) memcpy(b->p + b->len, d, n);
    b->len += n;
}
void buf_str(Buf *b, const char *s) {
    uint32_t n = s ? strlen(s) : 0;
    buf32(b, n);
    buf_add(b, s, n);
}

static void head(struct peer *p, uint8_t *d, uint8_t kind) {
    memcpy(d, &token, 8);
    memcpy(d + 8, &p->sess, 4);
    d[12] = kind;
}
static void put(struct peer *p, const uint8_t *d, size_t n) { sendto(sock, d, n, MSG_DONTWAIT, (struct sockaddr *)&p->addr, sizeof p->addr); }

// ---------- pictures ----------

// Sends queued picture packets at the link's speed, so a big frame does not flood it.
static void *pacer(void *arg) {
    struct peer *v = arg;
    uint64_t next = 0;
    struct pkt p;
    for (;;) {
        pthread_mutex_lock(&v->lock);
        while (!v->up || v->vtail == v->vhead) pthread_cond_wait(&v->wake, &v->lock);
        memcpy(&p, &v->ring[v->vtail % RING], sizeof p);
        v->vtail++;
        int r = v->rate;
        struct sockaddr_in to = v->addr;
        v->sent_bytes += p.len;
        pthread_mutex_unlock(&v->lock);
        uint64_t now = now_us();
        if (next < now) next = now;
        if (next > now + 1500) { usleep(next - now); now = now_us(); }
        uint32_t ms = now / 1000;
        memcpy(p.d + VHEAD - 4, &ms, 4);
        while (sendto(sock, p.d, p.len, 0, (struct sockaddr *)&to, sizeof to) < 0 && (errno == ENOBUFS || errno == EAGAIN)) usleep(500);
        next += (uint64_t)(p.len + 60) * 8 * 1000000 / (r + r / 4);
    }
    return NULL;
}

void net_frame(int who, uint32_t win, uint32_t frame, const uint8_t *d, size_t n) {
    struct peer *v = who >= 0 ? peers[who] : NULL;
    uint32_t nd = (n + FRAG - 1) / FRAG, np = nd / 10 + 1;
    if (!v || !nd || nd + np > RING / 2) return;
    pthread_mutex_lock(&v->lock);
    if (!v->up) { pthread_mutex_unlock(&v->lock); return; }
    if (v->vhead - v->vtail + nd + np > RING / 2) v->vtail = v->vhead;      // hopeless backlog; the viewer will ask again
    uint32_t base = v->vhead;
    for (uint32_t i = 0; i < nd + np; i++) {
        struct pkt *p = &v->ring[(base + i) % RING];
        uint16_t i16 = i, nd16 = nd, np16 = np;
        uint32_t n32 = n;
        uint8_t *h = p->d + HEAD;
        head(v, p->d, K_VIDEO);
        memcpy(h, &base, 4); memcpy(h + 4, &i16, 2); memcpy(h + 6, &nd16, 2); memcpy(h + 8, &np16, 2);
        h[10] = 0;
        memcpy(h + 11, &win, 4); memcpy(h + 15, &frame, 4); memcpy(h + 19, &n32, 4);
        if (i < nd) {
            size_t len = i == nd - 1 ? n - (size_t)i * FRAG : FRAG;
            memcpy(p->d + VHEAD, d + (size_t)i * FRAG, len);
            p->len = VHEAD + len;
        } else {                    // parity: XOR of every np-th fragment, so it also covers short bursts
            memset(p->d + VHEAD, 0, FRAG);
            p->len = VHEAD + FRAG;
            for (uint32_t k = i - nd; k < nd; k += np) {
                const uint8_t *s = d + (size_t)k * FRAG;
                size_t len = k == nd - 1 ? n - (size_t)k * FRAG : FRAG;
                for (size_t j = 0; j < len; j++) p->d[VHEAD + j] ^= s[j];
            }
        }
    }
    v->vhead = base + nd + np;
    pthread_cond_signal(&v->wake);
    pthread_mutex_unlock(&v->lock);
}

void net_audio(int who, const uint8_t *d, size_t n) {
    struct peer *v = who >= 0 ? peers[who] : NULL;
    uint8_t p[HEAD + FRAG];
    if (!v || n > FRAG) return;
    memcpy(p + HEAD, d, n);
    pthread_mutex_lock(&v->lock);
    if (v->up) { head(v, p, K_AUDIO); put(v, p, HEAD + n); }
    pthread_mutex_unlock(&v->lock);
}

int net_backlog_ms(int who) {
    struct peer *v = who >= 0 ? peers[who] : NULL;
    if (!v) return 0;
    pthread_mutex_lock(&v->lock);
    int ms = (uint64_t)(v->vhead - v->vtail) * (VHEAD + FRAG) * 8 * 1000 / v->rate;
    pthread_mutex_unlock(&v->lock);
    return ms;
}
int net_rate(int who) { return who >= 0 && peers[who] ? peers[who]->rate : RATE_MIN; }
bool net_up(int who) { return who >= 0 && peers[who] && peers[who]->up; }
uint64_t net_device(int who) { return net_up(who) ? peers[who]->device : 0; }

// ---------- reliable messages ----------

static int index_of(struct peer *v) { for (int i = 0; i < VIEWERS; i++) if (peers[i] == v) return i; return -1; }

static void send_rel(struct peer *v, struct rel *r) {
    r->at = now_ms();
    if (r->sends < 255) r->sends++;
    put(v, r->d, r->len);
}

static void fill(struct peer *v) {            // pending bytes into packets
    size_t off = 0;
    while (off < v->pending.len && v->out_next - v->out_una < WINDOW) {
        struct rel *r = &v->out[v->out_next % WINDOW];
        size_t n = v->pending.len - off < FRAG ? v->pending.len - off : FRAG;
        *r = (struct rel){.seq = v->out_next, .len = HEAD + 4 + n};
        head(v, r->d, K_REL);
        memcpy(r->d + HEAD, &v->out_next, 4);
        memcpy(r->d + HEAD + 4, v->pending.p + off, n);
        off += n;
        v->out_next++;
        send_rel(v, r);
    }
    if (off) memmove(v->pending.p, v->pending.p + off, v->pending.len -= off);
}

void net_send(int who, uint8_t type, Buf *b) {
    struct peer *v = who >= 0 ? peers[who] : NULL;
    if (v && v->up) {
        buf32(&v->pending, b->len);
        buf8(&v->pending, type);
        buf_add(&v->pending, b->p, b->len);
        fill(v);
    }
    b->len = 0;
}

static void reset(struct peer *v) {
    v->out_next = v->out_una = v->in_next = 0;
    v->pending.len = v->stream.len = 0;
    memset(v->in, 0, sizeof v->in);
    memset(v->out, 0, sizeof v->out);
    v->ack_due = false;
    pthread_mutex_lock(&v->lock);
    v->vtail = v->vhead;
    pthread_mutex_unlock(&v->lock);
}

static void got_rel(struct peer *v, const uint8_t *d, size_t n) {
    uint32_t seq;
    if (n < 4 || n > 4 + FRAG) return;
    memcpy(&seq, d, 4);
    v->ack_due = true;
    if (seq - v->in_next >= WINDOW) return;        // old, or absurd
    struct in *i = &v->in[seq % WINDOW];
    if (!i->have) { i->have = true; i->len = n - 4; memcpy(i->d, d + 4, n - 4); }
    while ((i = &v->in[v->in_next % WINDOW])->have) {
        buf_add(&v->stream, i->d, i->len);
        i->have = false;
        v->in_next++;
    }
    size_t off = 0;
    uint32_t len, s = v->sess;
    while (v->stream.len - off >= 5 && (memcpy(&len, v->stream.p + off, 4), len <= 64u << 20) && v->stream.len - off >= 5 + (size_t)len) {
        handler->message(index_of(v), v->stream.p[off + 4], v->stream.p + off + 5, len);
        if (s != v->sess || !v->up) return;
        off += 5 + len;
    }
    if (off) memmove(v->stream.p, v->stream.p + off, v->stream.len -= off);
}

static void got_ack(struct peer *v, const uint8_t *d, size_t n) {
    uint32_t cum, now = now_ms();
    uint64_t bits;
    if (n < 12) return;
    memcpy(&cum, d, 4);
    memcpy(&bits, d + 4, 8);
    if (cum - v->out_una > v->out_next - v->out_una) return;
    v->out_una = cum;
    int top = bits ? 63 - __builtin_clzll(bits) : -1;
    for (int k = 0; k <= top && cum + 1 + k != v->out_next; k++)
        if (bits >> k & 1) v->out[(cum + 1 + k) % WINDOW].acked = true;
    for (int k = -1; k < top; k++) {            // holes below something that arrived are lost
        struct rel *r = &v->out[(cum + 1 + k) % WINDOW];
        if (!r->acked && (int)(now - r->at) > (r->sends > 1 ? v->srtt : 15)) send_rel(v, r);
    }
    fill(v);
}

static void send_ack(struct peer *v) {
    uint8_t d[HEAD + 12];
    uint64_t bits = 0;
    for (int k = 0; k < 64; k++) if (v->in[(v->in_next + 1 + k) % WINDOW].have) bits |= 1ull << k;
    head(v, d, K_ACK);
    memcpy(d + HEAD, &v->in_next, 4);
    memcpy(d + HEAD + 4, &bits, 8);
    put(v, d, sizeof d);
    v->ack_due = false;
}

// The viewer says, ten times a second, how the pictures are arriving.
static void feedback(struct peer *v, const uint8_t *d, size_t n) {
    uint16_t lost, got, queue, rtt;
    if (n < 8) return;
    memcpy(&lost, d, 2); memcpy(&got, d + 2, 2); memcpy(&queue, d + 4, 2); memcpy(&rtt, d + 6, 2);
    if (rtt) v->srtt = rtt < 10 ? 10 : rtt;
    uint32_t now = now_ms(), dt = now - v->last;
    if (dt < 50) return;
    pthread_mutex_lock(&v->lock);
    int used = dt < 2000 ? (v->sent_bytes - v->last_bytes) * 8000 / dt : 0;
    v->last_bytes = v->sent_bytes;
    v->last = now;
    bool bad = queue > 80 || (lost > 4 && lost * 100 > (lost + got) * 8);
    if (bad && now - v->cut > (uint32_t)v->srtt + 100) { v->rate = v->rate * 4 / 5; v->cut = now; }
    else if (!bad && queue < 40 && used > v->rate / 3 && now - v->cut > 1000) v->rate += v->rate / 25;
    if (v->rate < RATE_MIN) v->rate = RATE_MIN;
    if (v->rate > RATE_MAX) v->rate = RATE_MAX;
    pthread_mutex_unlock(&v->lock);
}

// ---------- link ----------

static void drop(struct peer *v) {
    if (!v->up) return;
    pthread_mutex_lock(&v->lock);
    v->up = false;
    pthread_mutex_unlock(&v->lock);
    reset(v);
    handler->disconnected(index_of(v));
}
static void dismiss(struct peer *v) {
    if (v->up) { uint8_t b[HEAD]; head(v, b, K_BYE); put(v, b, HEAD); }
    drop(v);
}

// The same device again takes its old place; a new one takes a free place, or that of whoever has been silent longest.
static struct peer *place_for(uint64_t device) {
    struct peer *quiet = NULL;
    int at = -1;
    for (int i = 0; i < VIEWERS; i++) {
        struct peer *v = peers[i];
        if (v && v->device == device) return v;
        if (!v) { if (at < 0) at = i; continue; }
        if (!quiet || (quiet->up && (!v->up || (int32_t)(v->heard - quiet->heard) < 0))) quiet = v;
    }
    if (quiet && (at < 0 || !quiet->up)) return quiet;
    struct peer *v = calloc(1, sizeof *v);
    if (!v || !(v->ring = calloc(RING, sizeof *v->ring))) abort();
    v->srtt = 200;
    v->rate = 20000000;
    pthread_mutex_init(&v->lock, NULL);
    pthread_cond_init(&v->wake, NULL);
    peers[at] = v;
    pthread_t th;
    pthread_create(&th, NULL, pacer, v);
    pthread_detach(th);
    return v;
}

static void hello(uint32_t s, const struct sockaddr_in *from, const uint8_t *b, size_t len) {
    uint64_t device = 0;
    if (len >= 8) memcpy(&device, b, 8);
    struct peer *v = place_for(device);
    bool new = !v->up || s != v->sess || v->device != device;
    if (new) {
        dismiss(v);
        pthread_mutex_lock(&v->lock);
        if (v->device != device) { v->srtt = 200; v->rate = 20000000; }
        v->device = device; v->sess = s; v->addr = *from; v->up = true;
        pthread_mutex_unlock(&v->lock);
        v->heard = now_ms();
    }
    uint8_t d[HEAD];
    head(v, d, K_HELLO);
    put(v, d, HEAD);
    if (new) handler->connected(index_of(v));
}

void net_readable(void) {
    uint8_t d[2048];
    struct sockaddr_in from;
    for (int i = 0; i < 2000; i++) {
        socklen_t fl = sizeof from;
        ssize_t n = recvfrom(sock, d, sizeof d, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n < 0) return;
        uint64_t t;
        uint32_t s;
        if (n < HEAD) continue;
        memcpy(&t, d, 8);
        memcpy(&s, d + 8, 4);
        if (t != token) continue;
        uint8_t kind = d[12];
        const uint8_t *b = d + HEAD;
        size_t len = n - HEAD;
        if (kind == K_HELLO) { hello(s, &from, b, len); continue; }
        struct peer *v = NULL;
        for (int k = 0; k < VIEWERS; k++) if (peers[k] && peers[k]->up && peers[k]->sess == s) v = peers[k];
        if (!v) continue;
        if (memcmp(&v->addr, &from, sizeof from)) {     // the viewer changed network
            pthread_mutex_lock(&v->lock);
            v->addr = from;
            pthread_mutex_unlock(&v->lock);
        }
        v->heard = now_ms();
        if (kind == K_REL) got_rel(v, b, len);
        else if (kind == K_ACK) got_ack(v, b, len);
        else if (kind == K_PING) put(v, d, n);
        else if (kind == K_FEEDBACK) feedback(v, b, len);
        else if (kind == K_BYE) drop(v);
        else if (kind == K_NACK) {
            pthread_mutex_lock(&v->lock);
            for (; len >= 4; b += 4, len -= 4) {
                uint32_t q;
                memcpy(&q, b, 4);
                if (v->vhead - q > RING || (int32_t)(q - v->vtail) >= 0) continue;    // gone, or not sent yet
                struct pkt *p = &v->ring[q % RING];
                p->d[HEAD + 10] = 1;
                put(v, p->d, p->len);
            }
            pthread_mutex_unlock(&v->lock);
        }
    }
}

static void tick(struct peer *v) {
    uint32_t now = now_ms();
    if ((int)(now - v->heard) > 10000) { drop(v); return; }
    if (v->ack_due) send_ack(v);
    for (uint32_t s = v->out_una; s != v->out_next; s++) {
        struct rel *r = &v->out[s % WINDOW];
        int wait = r->sends == 1 && r->len < 300 ? 12 : v->srtt * 3 / 2 + 30;  // small ones go twice, in case one is lost
        if (r->sends > 3) wait *= 2;
        if (!r->acked && (int)(now - r->at) > wait) send_rel(v, r);
    }
}
void net_tick(void) { for (int i = 0; i < VIEWERS; i++) if (net_up(i)) tick(peers[i]); }

int net_start(const char *addr, int port, uint64_t t, const struct net_handler *h) {
    token = t;
    handler = h;
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    fcntl(sock, F_SETFD, FD_CLOEXEC);
    int big = 8 << 20, tos = 0x88;
    if (setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof big) < 0) {      // macOS refuses more than its limit
        big = 4 << 20;
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    }
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    setsockopt(sock, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, addr, &a.sin_addr) != 1 || bind(sock, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "anywin: can't listen on %s:%d: %s\n", addr, port, strerror(errno));
        close(sock);
        return -1;
    }
    return sock;
}

bool net_tailscale_address(char *out, size_t cap) {
    struct ifaddrs *all, *a;
    bool ok = false;
    if (getifaddrs(&all) < 0) return false;
    for (a = all; a && !ok; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
        if (strncmp(a->ifa_name, "tailscale", 9) && strncmp(a->ifa_name, "utun", 4)) continue;
        struct in_addr ip = ((struct sockaddr_in *)a->ifa_addr)->sin_addr;
        if (ntohl(ip.s_addr) >> 22 == 0x64400000u >> 22) ok = inet_ntop(AF_INET, &ip, out, cap);    // 100.64.0.0/10
    }
    freeifaddrs(all);
    return ok;
}

// What lets a viewer in. It lasts, so that a paired phone stays paired; delete the file to lock everyone out.
bool net_key(uint64_t *key) {
    const char *home = getenv("HOME");
    char dir[256], path[300];
    if (!home) return false;
    snprintf(dir, sizeof dir, "%s/.local/state/anywin", home);
    for (char *c = dir + strlen(home) + 1; (c = strchr(c, '/')); c++) { *c = 0; mkdir(dir, 0700); *c = '/'; }
    mkdir(dir, 0700);
    snprintf(path, sizeof path, "%s/key", dir);
    int f = open(path, O_RDONLY | O_CLOEXEC);
    bool ok = f >= 0 && read(f, key, sizeof *key) == sizeof *key && *key;
    if (f >= 0) close(f);
    if (ok) return true;
    if (getentropy(key, sizeof *key)) return false;
    unlink(path);
    f = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    ok = f >= 0 && write(f, key, sizeof *key) == sizeof *key;
    if (f >= 0) close(f);
    return ok;
}
