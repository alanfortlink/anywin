// anywin-server: a compositor with no screen. Every window is drawn on its own, at the size of the
// viewer's window, and streamed. Apps belong to this process, so they outlive the viewers.
// Several viewers can be connected. Each window is on one of them; opening it on another moves it there.
#define _GNU_SOURCE
#include "enc.h"
#include "audio.h"
#include "net.h"
#include <dirent.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <libavutil/pixfmt.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/interface.h>
#include <wlr/render/pass.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include <wlr/util/transform.h>
#include <wlr/xwayland.h>
#include <xkbcommon/xkbcommon.h>
#include <zlib.h>

#define LISTEN(sig, l, fn) ((l)->notify = (fn), wl_signal_add((sig), (l)))
#define PORT 47810
#define MAX_CLIP (4u << 20)

enum kind { TOP, POPUP, X11, X11_MENU };

struct view {
    uint32_t id;
    enum kind kind;
    struct wl_list link;            // views, newest first
    struct wlr_xdg_surface *xdg;
    struct wlr_xwayland_surface *x;
    struct wlr_surface *surface;    // set while mapped
    char app[128];                  // desktop entry it was started from
    uint64_t owner;                 // the device it is shown on, also while that is away
    bool hidden, covered;           // closed in the viewer; not on screen there
    int w, h;                       // size asked for by the viewer, 0 if none yet
    float scale;
    struct wlr_box bounds;          // the viewer's screen, relative to the window
    int sent_w, sent_h;
    struct wlr_box sent_box;

    uint64_t hash;
    bool force, key;
    int refine;
    uint32_t last, idle, born;
    struct wlr_buffer *buf;
    uint8_t *px;
    int pw, ph, vw, vh;
    uint32_t frame;
    float finger;                   // what this app makes of a finger's scrolling, 0 until known
    struct enc *enc;

    struct wl_listener commit, map, unmap, destroy, title, app_id, parent, reposition, move, resize,
        maximize, fullscreen, associate, dissociate, configure, geometry;
};

static struct wl_display *display;
static struct wl_event_loop *loop;
static struct wlr_backend *backend;
static struct wlr_renderer *renderer;
static struct wlr_allocator *allocator;
static const struct wlr_drm_format *format;
static struct wlr_compositor *compositor;
static struct wlr_output *output;
static struct wlr_seat *seat;
static struct wlr_keyboard keyboard;
static struct wlr_xwayland *xwayland;
static struct wl_list views;
static uint32_t next_id = 1;
static struct view *focused;
static struct wlr_box screen = {0, 0, 2560, 1400};
static char config_dir[256];

static Buf msg;
static struct viewer {
    bool half;                      // it can't decode full colour
    uint32_t input;                 // its number for its latest click or key
    struct view *focus;             // the window with the keyboard there
} viewers[VIEWERS];
static int active = -1;             // whoever used the keyboard or mouse last: gets the sound, the cursor and what is copied

// ---------- views ----------

static struct view *by_id(uint32_t id) {
    struct view *v;
    wl_list_for_each(v, &views, link) if (v->id == id) return v;
    return NULL;
}
static bool is_popup(struct view *v) { return v->kind == POPUP || v->kind == X11_MENU; }

static struct view *by_surface(struct wlr_surface *s) {
    struct view *v;
    if (!s) return NULL;
    s = wlr_surface_get_root_surface(s);
    wl_list_for_each(v, &views, link) if ((v->xdg && v->xdg->surface == s) || (v->x && v->x->surface == s)) return v;
    return NULL;
}

static struct wlr_box geometry(struct view *v) {
    struct wlr_box b = {0, 0, v->surface->current.width, v->surface->current.height};
    if (v->xdg && v->xdg->geometry.width > 0 && v->xdg->geometry.height > 0) b = v->xdg->geometry;
    return b;
}

// The window a popup belongs to, and where it is in there.
static struct view *popup_parent(struct view *v, int *x, int *y) {
    *x = *y = 0;
    if (v->kind == X11_MENU) {
        struct view *p = NULL;
        for (struct wlr_xwayland_surface *q = v->x->parent; q && !p; q = q->parent) {
            p = q->surface ? by_surface(q->surface) : NULL;
            if (p && p->kind != X11) p = NULL;
        }
        if (!p && focused && focused->kind == X11) p = focused;
        if (!p) wl_list_for_each(p, &views, link) if (p->kind == X11 && p->surface) break;
        if (!p || &p->link == &views) return NULL;
        *x = v->x->x - p->x->x;
        *y = v->x->y - p->x->y;
        return p;
    }
    struct wlr_xdg_surface *s = v->xdg;
    while (s && s->role == WLR_XDG_SURFACE_ROLE_POPUP && s->popup) {
        *x += s->popup->current.geometry.x;
        *y += s->popup->current.geometry.y;
        s = s->popup->parent ? wlr_xdg_surface_try_from_wlr_surface(s->popup->parent) : NULL;
    }
    return s ? by_surface(s->surface) : NULL;
}

// Who shows a window (or the window a menu belongs to); -1 if that device is away.
static int viewer_of(struct view *v) {
    int x, y;
    if (is_popup(v) && !(v = popup_parent(v, &x, &y))) return -1;
    for (int i = 0; i < VIEWERS; i++) if (net_up(i) && net_device(i) == v->owner) return i;
    return -1;
}

static void tell_to(struct view *v, int who) {      // describe a window to a viewer
    if (!v->surface || !net_up(who)) return;
    struct wlr_box g = geometry(v);
    if (is_popup(v)) {
        int x, y;
        struct view *p = popup_parent(v, &x, &y);
        if (!p || p->hidden || p->owner != net_device(who)) return;
        v->scale = p->scale;
        v->sent_box = (struct wlr_box){x, y, g.width, g.height};
        buf32(&msg, v->id); buf32(&msg, p->id);
        buf32(&msg, x); buf32(&msg, y);
        buf16(&msg, g.width); buf16(&msg, g.height);
        net_send(who, 'P', &msg);
        return;
    }
    const char *app = v->xdg ? v->xdg->toplevel->app_id : v->x->class, *title = v->xdg ? v->xdg->toplevel->title : v->x->title;
    struct view *parent = NULL;
    int minw = 0, minh = 0, maxw = 0, maxh = 0;
    if (v->xdg) {
        struct wlr_xdg_toplevel *t = v->xdg->toplevel;
        if (t->parent) parent = by_surface(t->parent->base->surface);
        minw = t->current.min_width; minh = t->current.min_height;
        maxw = t->current.max_width; maxh = t->current.max_height;
    } else if (v->x->parent) parent = by_surface(v->x->parent->surface);
    bool fixed = minw && minh && minw == maxw && minh == maxh;
    v->sent_w = g.width; v->sent_h = g.height;
    bool here = v->owner == net_device(who);
    buf32(&msg, v->id); buf32(&msg, parent ? parent->id : 0);
    buf8(&msg, (parent || fixed ? 1 : 0) | (v->hidden || !here ? 2 : 0) | (!v->hidden && !here && viewer_of(v) >= 0 ? 4 : 0));
    buf16(&msg, g.width); buf16(&msg, g.height);
    buf16(&msg, minw); buf16(&msg, minh);
    buf_str(&msg, app); buf_str(&msg, title); buf_str(&msg, v->app);
    net_send(who, 'W', &msg);
}
static void tell(struct view *v) { for (int i = 0; i < VIEWERS; i++) tell_to(v, i); }

static void tell_id(int who, uint8_t type, uint32_t id) { buf32(&msg, id); net_send(who, type, &msg); }

static void set_focus(struct view *v) {
    if (v && (is_popup(v) || !v->surface)) return;
    if (focused == v) return;
    struct view *old = focused, *p, *tmp;
    if (old && old->surface) {
        // Clicking elsewhere closes menus, as it would on one desktop.
        bool again = true;
        while (again) {
            again = false;
            wl_list_for_each_safe(p, tmp, &views, link) {
                int x, y;
                if (p->kind == POPUP && p->surface && p->xdg->popup && p->xdg->popup->seat && popup_parent(p, &x, &y) == old) {
                    wlr_xdg_popup_destroy(p->xdg->popup);
                    again = true;
                    break;
                }
            }
        }
        if (old->xdg) wlr_xdg_toplevel_set_activated(old->xdg->toplevel, false);
        else wlr_xwayland_surface_activate(old->x, false);
    }
    focused = v;
    if (!v) { wlr_seat_keyboard_notify_clear_focus(seat); return; }
    if (v->xdg) wlr_xdg_toplevel_set_activated(v->xdg->toplevel, true);
    else {
        wlr_xwayland_surface_activate(v->x, true);
        wlr_xwayland_surface_restack(v->x, NULL, XCB_STACK_MODE_ABOVE);
    }
    wlr_seat_keyboard_notify_enter(seat, v->surface, keyboard.keycodes, keyboard.num_keycodes, &keyboard.modifiers);
}

// Each app is started in a session of its own, which tells what belongs to it. Whatever is run inside a terminal
// has another session, so quitting the terminal leaves background jobs and tmux alone.
static struct started {
    pid_t sid;
    char id[128], token[64];
    uint32_t at, quit_at;           // quit_at: 0 unless asked to quit
    uint64_t owner;                 // the device that asked for it
    bool shown;                     // has had a window
} *started;
static int num_started;
static struct wlr_xdg_activation_v1 *activation;

// The desktop entry an app came from. The session tells, or the environment our launcher leaves; Chromium wipes that.
// When a browser that is already running opens the window, on_activate mostly knows; but a browser in use ignores our
// token, so a web app's window also goes to what was started last and has shown nothing yet.
static pid_t view_pid(struct view *v) {
    pid_t pid = 0;
    if (v->x) pid = v->x->pid;
    else wl_client_get_credentials(wl_resource_get_client(v->xdg->surface->resource), &pid, NULL, NULL);
    return pid;
}
static uint64_t active_owner;         // also when that device is away
static void find_app(struct view *v) {
    pid_t pid = view_pid(v), sid = pid > 0 ? getsid(pid) : -1;
    struct started *own = NULL;
    for (int i = 0; i < num_started; i++) if (started[i].sid == sid) own = &started[i];
    const char *class = v->xdg ? v->xdg->toplevel->app_id : NULL;
    if (class && !strncmp(class, "chrome-", 7) && !(own && !own->shown))
        for (int i = num_started - 1; i >= 0; i--)
            if (!started[i].shown && now_ms() - started[i].at < 15000) { own = &started[i]; break; }
    if (own) { if (!own->shown) v->owner = own->owner; own->shown = true; snprintf(v->app, sizeof v->app, "%s", own->id); return; }
    char path[64], *env = NULL;
    size_t cap = 0, n;
    snprintf(path, sizeof path, "/proc/%d/environ", pid);
    FILE *f = pid > 0 ? fopen(path, "r") : NULL;
    if (!f) return;
    while ((ssize_t)(n = getdelim(&env, &cap, 0, f)) > 0)
        if (!strncmp(env, "ANYWIN_APP=", 11)) snprintf(v->app, sizeof v->app, "%s", env + 11);
    free(env);
    fclose(f);
}

static void mapped(struct view *v, struct wlr_surface *s) {
    v->surface = s;
    v->force = true;
    v->hash = 0;
    v->key = true;
    if (!is_popup(v)) {
        v->owner = active_owner;
        if (!v->app[0]) find_app(v);
        struct view *p = v->xdg ? (v->xdg->toplevel->parent ? by_surface(v->xdg->toplevel->parent->base->surface) : NULL)
            : v->x->parent ? by_surface(v->x->parent->surface) : NULL;
        if (p) v->owner = p->owner;
        v->hidden = false;
        if (!v->enc) v->enc = enc_create(v->id);
    }
    wlr_surface_send_enter(s, output);
    tell(v);
}

static void unmapped(struct view *v) {
    if (!v->surface) return;
    if (focused == v) { focused = NULL; wlr_seat_keyboard_notify_clear_focus(seat); }
    for (int i = 0; i < VIEWERS; i++) if (viewers[i].focus == v) viewers[i].focus = NULL;
    v->surface = NULL;
    enc_destroy(v->enc);
    v->enc = NULL;
    v->w = v->h = 0;
    for (int i = 0; i < VIEWERS; i++) tell_id(i, 'D', v->id);
}

static struct view *new_view(enum kind kind) {
    struct view *v = calloc(1, sizeof *v);
    v->id = next_id++;
    v->kind = kind;
    v->scale = 1;
    v->born = now_ms();
    wl_list_insert(&views, &v->link);
    return v;
}

static void free_view(struct view *v) {
    unmapped(v);
    if (v->buf) wlr_buffer_drop(v->buf);
    wl_list_remove(&v->link);
    free(v->px);
    free(v);
}

// ---------- drawing ----------

struct hashing { uint64_t h; float scale; };
static void hash_surface(struct wlr_surface *s, int x, int y, void *data) {
    struct hashing *c = data;
    uint64_t in[3] = {(uintptr_t)s, s->current.seq, (uint64_t)(uint32_t)x << 32 | (uint32_t)y};
    for (int i = 0; i < 3; i++) c->h = (c->h ^ in[i]) * 0x9E3779B97F4A7C15ull, c->h ^= c->h >> 29;
    wlr_surface_send_enter(s, output);
    wlr_fractional_scale_v1_notify_scale(s, c->scale);
    wlr_surface_set_preferred_buffer_scale(s, (int)ceilf(c->scale));
}
static uint64_t surface_hash(struct wlr_surface *s, float scale) {
    struct hashing c = {1, scale};
    wlr_surface_for_each_surface(s, hash_surface, &c);
    return c.h;
}

static void done_surface(struct wlr_surface *s, int x, int y, void *data) {
    (void)x; (void)y;
    wlr_surface_send_frame_done(s, data);
}
static void frame_done(struct wlr_surface *s) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_surface_for_each_surface(s, done_surface, &now);
}

struct drawing { struct wlr_render_pass *pass; struct wlr_buffer *buf; int ox, oy; float scale; };
static void draw_surface(struct wlr_surface *s, int x, int y, void *data) {
    struct drawing *d = data;
    struct wlr_texture *t = wlr_surface_get_texture(s);
    if (!t) return;
    int x1 = lroundf((x - d->ox) * d->scale), y1 = lroundf((y - d->oy) * d->scale);
    int x2 = lroundf((x - d->ox + s->current.width) * d->scale), y2 = lroundf((y - d->oy + s->current.height) * d->scale);
    struct wlr_render_texture_options o = {
        .texture = t,
        .dst_box = {x1, y1, x2 - x1, y2 - y1},
        .transform = wlr_output_transform_invert(s->current.transform),
    };
    wlr_surface_get_buffer_source_box(s, &o.src_box);
    bool swapped = s->current.transform & WL_OUTPUT_TRANSFORM_90;
    int tw = swapped ? (int)o.src_box.height : (int)o.src_box.width;
    if (tw == x2 - x1) o.filter_mode = WLR_SCALE_FILTER_NEAREST;        // 1:1 stays exact
    struct wlr_linux_drm_syncobj_surface_v1_state *sync = wlr_linux_drm_syncobj_v1_get_surface_state(s);
    if (sync && sync->acquire_timeline) {
        o.wait_timeline = sync->acquire_timeline;
        o.wait_point = sync->acquire_point;
        if (s->buffer) wlr_linux_drm_syncobj_v1_state_signal_release_with_buffer(sync, &s->buffer->base);
    }
    wlr_render_pass_add_texture(d->pass, &o);
}

// Draws a surface and reads it back as BGRA. *buf is kept for the next time.
static bool capture(struct wlr_surface *s, struct wlr_box g, float scale, int pw, int ph, bool opaque, struct wlr_buffer **buf, uint8_t *px) {
    if (*buf && ((*buf)->width != pw || (*buf)->height != ph)) { wlr_buffer_drop(*buf); *buf = NULL; }
    if (!*buf) *buf = wlr_allocator_create_buffer(allocator, pw, ph, format);
    if (!*buf) return false;
    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(renderer, *buf, NULL);
    if (!pass) return false;
    wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
        .box = {0, 0, pw, ph}, .color = {0, 0, 0, opaque ? 1 : 0}, .blend_mode = WLR_RENDER_BLEND_MODE_NONE});
    struct drawing d = {pass, *buf, g.x, g.y, scale};
    wlr_surface_for_each_surface(s, draw_surface, &d);
    if (!wlr_render_pass_submit(pass)) return false;
    struct wlr_texture *t = wlr_texture_from_buffer(renderer, *buf);
    if (!t) return false;
    bool ok = wlr_texture_read_pixels(t, &(struct wlr_texture_read_pixels_options){.data = px, .format = DRM_FORMAT_ARGB8888, .stride = pw * 4});
    wlr_texture_destroy(t);
    return ok;
}

static bool add_zlib(Buf *b, const uint8_t *px, size_t n) {
    uLongf len = compressBound(n);
    uint8_t *z = malloc(len);
    bool ok = compress2(z, &len, px, n, 1) == Z_OK;
    if (ok) buf_add(b, z, len);
    free(z);
    return ok;
}

static void submit(struct view *v, bool key, int who) {
    if (is_popup(v)) {                          // menus go as exact pictures with transparency
        Buf b = {0};
        buf8(&b, 1); buf8(&b, 1);
        buf16(&b, v->vw); buf16(&b, v->vh); buf16(&b, v->pw); buf16(&b, v->ph);
        buf32(&b, now_ms()); buf32(&b, viewers[who].input);
        if (add_zlib(&b, v->px, (size_t)v->pw * v->ph * 4)) net_frame(who, v->id, v->frame++, b.p, b.len);
        free(b.p);
        return;
    }
    int busy = 0;
    struct view *o;
    uint32_t now = now_ms();
    wl_list_for_each(o, &views, link) if (o->enc && !o->hidden && o->owner == v->owner && now - o->last < 1000) busy++;
    enc_submit(v->enc, who, v->px, v->pw * 4, AV_PIX_FMT_BGR0, v->vw, v->vh, v->pw, v->ph, key, net_rate(who) / 100 * 85 / (busy > 1 ? busy : 1), viewers[who].input, viewers[who].half);
}

static void step(struct view *v, uint32_t now) {
    if (!v->surface) return;
    struct view *p = v;
    int x = 0, y = 0;
    if (is_popup(v)) p = popup_parent(v, &x, &y);
    int who = viewer_of(v);
    // Windows out of sight still update once a second, so they are nearly right when they come back.
    if (!p || who < 0 || p->hidden || (p->covered && !is_popup(v) && !v->key && now - v->last < 1000)) {
        if (now - v->idle > 1000) { v->idle = now; frame_done(v->surface); }       // keep apps alive, slowly
        return;
    }
    if (v->enc && !enc_ready(v->enc)) return;
    if (net_backlog_ms(who) > 40) return;
    struct wlr_box g = geometry(v);
    if (is_popup(v)) {
        v->scale = p->scale;
        if (x != v->sent_box.x || y != v->sent_box.y || g.width != v->sent_box.width || g.height != v->sent_box.height) tell(v);
    }
    uint64_t h = surface_hash(v->surface, v->scale);
    if (h == v->hash && !v->force && !v->key) {
        // Nothing moved: send the same picture a few more times, so it sharpens.
        if (v->refine && v->enc && now - v->last > 40) { v->refine--; v->last = now; submit(v, false, who); }
        return;
    }
    int vw = ceilf(g.width * v->scale), vh = ceilf(g.height * v->scale);
    if (vw < 1 || vh < 1 || vw > 8192 || vh > 8192) { frame_done(v->surface); return; }
    // Padded, so that dragging an edge does not restart the encoder at every pixel.
    int pw = vw, ph = vh;
    if (v->enc) { pw = (vw + 255) & ~255; ph = (vh + 127) & ~127; }
    size_t n = (size_t)pw * ph * 4;
    uint8_t *px = malloc(n);
    if (!capture(v->surface, g, v->scale, pw, ph, v->enc != NULL, &v->buf, px)) {
        wlr_log(WLR_ERROR, "could not draw window %u (%dx%d)", v->id, pw, ph);
        free(px);
        frame_done(v->surface);
        v->hash = h;
        v->force = false;
        return;
    }
    v->hash = h;
    bool same = v->px && !v->force && !v->key && v->pw == pw && v->ph == ph && v->vw == vw && v->vh == vh && !memcmp(v->px, px, n);
    if (same) free(px);
    else {
        free(v->px);
        v->px = px; v->pw = pw; v->ph = ph; v->vw = vw; v->vh = vh;
        submit(v, v->key, who);
        v->key = v->force = false;
        v->refine = 5;
        v->last = now;
    }
    frame_done(v->surface);
}

// ---------- cursor ----------

static struct wlr_surface *cursor_surface;
static struct wl_listener cursor_gone;
static int hot_x, hot_y;
static uint64_t cursor_hash;

static void on_cursor_gone(struct wl_listener *l, void *d) {
    (void)d;
    wl_list_remove(&l->link);
    cursor_surface = NULL;
}
static void forget_cursor(void) {
    if (cursor_surface) wl_list_remove(&cursor_gone.link);
    cursor_surface = NULL;
}
static char cursor_name[40] = "default";
static bool cursor_hidden;

static void send_cursor(void) {
    buf8(&msg, cursor_hidden ? 0 : 1);
    buf_str(&msg, cursor_name);
    net_send(active, 'C', &msg);
}

static void step_cursor(void) {
    struct wlr_surface *s = cursor_surface;
    if (!s || !net_up(active)) return;
    float scale = focused ? focused->scale : 1;
    uint64_t h = surface_hash(s, scale) ^ (uint64_t)(hot_x * 64 + hot_y) << 20;
    if (h == cursor_hash) return;
    frame_done(s);
    if (!wlr_surface_has_buffer(s)) return;
    cursor_hash = h;
    int w = ceilf(s->current.width * scale), hh = ceilf(s->current.height * scale);
    if (w < 1 || hh < 1 || w > 512 || hh > 512) return;
    uint8_t *px = malloc((size_t)w * hh * 4);
    static struct wlr_buffer *buf;
    if (capture(s, (struct wlr_box){0}, scale, w, hh, false, &buf, px)) {
        buf8(&msg, 2);
        buf16(&msg, w); buf16(&msg, hh); buf16(&msg, hot_x); buf16(&msg, hot_y);
        buf16(&msg, scale * 120);
        if (add_zlib(&msg, px, (size_t)w * hh * 4)) net_send(active, 'C', &msg);
        msg.len = 0;
    }
    free(px);
}

static void on_set_cursor(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_seat_pointer_request_set_cursor_event *e = data;
    if (e->seat_client != seat->pointer_state.focused_client) return;
    forget_cursor();
    cursor_hash = 0;
    hot_x = e->hotspot_x; hot_y = e->hotspot_y;
    cursor_hidden = !e->surface;
    if (!e->surface) { send_cursor(); return; }
    cursor_surface = e->surface;
    LISTEN(&e->surface->events.destroy, &cursor_gone, on_cursor_gone);
}

static void on_cursor_shape(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *e = data;
    if (e->seat_client != seat->pointer_state.focused_client) return;
    const char *n = wlr_cursor_shape_v1_name(e->shape);
    bool same = !cursor_surface && !cursor_hidden && !strcmp(n, cursor_name);
    forget_cursor();
    cursor_hidden = false;
    snprintf(cursor_name, sizeof cursor_name, "%s", n);
    if (!same) send_cursor();
}

// ---------- clipboard ----------

static char *clip_in;               // text copied in the viewer
static size_t clip_len;

struct clip_write { char *p; size_t n; int fd; };
static void *clip_writer(void *arg) {
    struct clip_write *w = arg;
    size_t off = 0;
    while (off < w->n) {
        ssize_t k = write(w->fd, w->p + off, w->n - off);
        if (k <= 0) break;
        off += k;
    }
    close(w->fd);
    free(w->p);
    free(w);
    return NULL;
}
static void ours_send(struct wlr_data_source *s, const char *mime, int32_t fd) {
    (void)s; (void)mime;
    struct clip_write *w = malloc(sizeof *w);
    *w = (struct clip_write){malloc(clip_len + 1), clip_len, fd};
    memcpy(w->p, clip_in, clip_len);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    pthread_t t;
    pthread_create(&t, NULL, clip_writer, w);
    pthread_detach(t);
}
static void ours_destroy(struct wlr_data_source *s) { free(s); }
static const struct wlr_data_source_impl ours = {.send = ours_send, .destroy = ours_destroy};

static void set_clipboard(const uint8_t *p, size_t n) {
    free(clip_in);
    clip_in = malloc(n + 1);
    memcpy(clip_in, p, n);
    clip_len = n;
    struct wlr_data_source *s = calloc(1, sizeof *s);
    wlr_data_source_init(s, &ours);
    const char *types[] = {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"};
    for (size_t i = 0; i < sizeof types / sizeof *types; i++) *(char **)wl_array_add(&s->mime_types, sizeof(char *)) = strdup(types[i]);
    wlr_seat_set_selection(seat, s, wl_display_next_serial(display));
}

struct clip_read { Buf b; struct wl_event_source *src; };
static struct clip_read *reading;
static int on_clip(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct clip_read *r = data;
    char tmp[65536];
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n > 0 && r->b.len + n <= MAX_CLIP) { buf_add(&r->b, tmp, n); return 0; }
    if (n == 0 && r == reading && r->b.len) net_send(active, 'T', &r->b);
    if (r == reading) reading = NULL;
    wl_event_source_remove(r->src);
    close(fd);
    free(r->b.p);
    free(r);
    return 0;
}
static void on_selection(struct wl_listener *l, void *data) {
    (void)l; (void)data;
    struct wlr_data_source *s = seat->selection_source;
    if (!s || s->impl == &ours || !net_up(active)) return;
    const char *best = NULL;
    char **m;
    wl_array_for_each(m, &s->mime_types) {
        if (!strcmp(*m, "text/plain;charset=utf-8")) { best = *m; break; }
        if (!strcmp(*m, "UTF8_STRING") || (!best && !strcmp(*m, "text/plain"))) best = *m;
    }
    int fd[2];
    if (!best || pipe2(fd, O_CLOEXEC) < 0) return;
    fcntl(fd[0], F_SETFL, O_NONBLOCK);
    wlr_data_source_send(s, best, fd[1]);       // closes fd[1]
    reading = calloc(1, sizeof *reading);
    reading->src = wl_event_loop_add_fd(loop, fd[0], WL_EVENT_READABLE, on_clip, reading);
}
static void on_request_selection(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_seat_request_set_selection_event *e = data;
    wlr_seat_set_selection(seat, e->source, e->serial);
}
static void on_request_primary(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_seat_request_set_primary_selection_event *e = data;
    wlr_seat_set_primary_selection(seat, e->source, e->serial);
}

// ---------- input ----------

static int buttons;
static struct wlr_surface *held;        // the surface a button went down on keeps the pointer
static struct wl_listener held_gone;
static double held_dx, held_dy;
static struct view *held_view;

static void let_go(void) {
    if (held) wl_list_remove(&held_gone.link);
    held = NULL;
}
static void on_held_gone(struct wl_listener *l, void *d) { (void)l; (void)d; let_go(); }

static void point(struct view *v, double x, double y) {
    if (!v->surface) return;
    uint32_t now = now_ms();
    struct wlr_box g = geometry(v);
    x += g.x; y += g.y;
    if (held && !seat->drag) {
        if (v != held_view) {                   // dragging from a window into its menu, or back
            int ax, ay, bx = 0, by = 0;
            if (is_popup(v) && popup_parent(v, &ax, &ay)) { bx = ax; by = ay; }
            if (is_popup(held_view) && popup_parent(held_view, &ax, &ay)) { bx -= ax; by -= ay; }
            struct wlr_box hg = held_view->surface ? geometry(held_view) : g;
            x += bx - g.x + hg.x; y += by - g.y + hg.y;
        }
        wlr_seat_pointer_notify_motion(seat, now, x - held_dx, y - held_dy);
        wlr_seat_pointer_notify_frame(seat);
        return;
    }
    double sx, sy;
    struct wlr_surface *s = wlr_surface_surface_at(v->surface, x, y, &sx, &sy);
    if (s) {
        wlr_seat_pointer_notify_enter(seat, s, sx, sy);
        wlr_seat_pointer_notify_motion(seat, now, sx, sy);
        held_dx = x - sx; held_dy = y - sy;
    } else wlr_seat_pointer_notify_clear_focus(seat);
    wlr_seat_pointer_notify_frame(seat);
}

static void press(struct view *v, double x, double y, uint32_t button, bool down) {
    point(v, x, y);
    if (down) {
        if (!buttons++ && seat->pointer_state.focused_surface) {
            let_go();
            held = seat->pointer_state.focused_surface;
            held_view = v;
            LISTEN(&held->events.destroy, &held_gone, on_held_gone);
        }
    } else if (buttons && !--buttons) let_go();
    wlr_seat_pointer_notify_button(seat, now_ms(), button, down ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
    wlr_seat_pointer_notify_frame(seat);
    if (!down && !buttons) point(v, x, y);
}

// Chromium takes a finger's travel for wheel clicks, which makes it 7.5 times as far; X11 has clicks only.
// Everything built on Chromium has this file next to its program.
static float finger_scale(struct view *v) {
    if (v->x) return 15.f / 53;
    pid_t pid = 0;
    char path[4200], exe[4096];
    wl_client_get_credentials(wl_resource_get_client(v->surface->resource), &pid, NULL, NULL);
    snprintf(path, sizeof path, "/proc/%d/exe", pid);
    ssize_t n = readlink(path, exe, sizeof exe - 1);
    if (n <= 0) return 1;
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) *slash = 0;
    snprintf(path, sizeof path, "%s/chrome_100_percent.pak", exe);
    return access(path, F_OK) ? 1 : 1 / 7.5f;
}
// The viewer coasts by itself. An app told "the finger left" right after moving would coast too, at a speed made up
// from how the packets bunched together, so it is told a little later, when nothing moves any more.
static uint32_t stop_at;
static void stop_scroll(void) {
    if (!stop_at || (int32_t)(now_ms() - stop_at) < 0) return;
    stop_at = 0;
    for (int a = 0; a < 2; a++)
        wlr_seat_pointer_notify_axis(seat, now_ms(), a, 0, 0, WL_POINTER_AXIS_SOURCE_FINGER, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
    wlr_seat_pointer_notify_frame(seat);
}
static void scroll(struct view *v, double x, double y, float dx, float dy, int dx120, int dy120, uint8_t flags) {
    point(v, x, y);
    enum wl_pointer_axis_source src = flags & 1 ? WL_POINTER_AXIS_SOURCE_FINGER : WL_POINTER_AXIS_SOURCE_WHEEL;
    bool stop = flags & 2;
    if (flags & 1 && v->surface) {
        if (!v->finger) v->finger = finger_scale(v);
        dx *= v->finger; dy *= v->finger;
    }
    enum wl_pointer_axis_relative_direction dir = flags & 4 ? WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED : WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL;
    stop_at = stop ? (now_ms() + 260) | 1 : 0;
    if (!dx && !dy) return;
    if (dy) wlr_seat_pointer_notify_axis(seat, now_ms(), WL_POINTER_AXIS_VERTICAL_SCROLL, dy, dy120, src, dir);
    if (dx) wlr_seat_pointer_notify_axis(seat, now_ms(), WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx, dx120, src, dir);
    wlr_seat_pointer_notify_frame(seat);
}

static void key(uint32_t code, bool down) {
    bool is = false;
    for (size_t i = 0; i < keyboard.num_keycodes; i++) is |= keyboard.keycodes[i] == code;
    if (is == down) return;
    struct wlr_keyboard_key_event e = {.time_msec = now_ms(), .keycode = code, .update_state = true,
        .state = down ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED};
    wlr_keyboard_notify_key(&keyboard, &e);
}
static void release_all(void) {
    while (keyboard.num_keycodes) key(keyboard.keycodes[0], false);
    while (buttons) { wlr_seat_pointer_notify_button(seat, now_ms(), 0x110, WL_POINTER_BUTTON_STATE_RELEASED); buttons--; }
    wlr_seat_pointer_notify_frame(seat);
    let_go();
}
static void on_key(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_keyboard_key_event *e = data;
    wlr_seat_keyboard_notify_key(seat, e->time_msec, e->keycode, e->state);
}
static void on_modifiers(struct wl_listener *l, void *data) {
    (void)l; (void)data;
    wlr_seat_keyboard_notify_modifiers(seat, &keyboard.modifiers);
}
static void on_request_drag(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_seat_request_start_drag_event *e = data;
    if (wlr_seat_validate_pointer_grab_serial(seat, e->origin, e->serial)) wlr_seat_start_pointer_drag(seat, e->drag, e->serial);
    else wlr_data_source_destroy(e->drag->source);
}

// ---------- apps ----------

static void close_view(struct view *v) {
    if (v->xdg) wlr_xdg_toplevel_send_close(v->xdg->toplevel);
    else wlr_xwayland_surface_close(v->x);
}

// Cmd+Q: ask all windows of the app to close, so that it can offer to save. If it then stays on without a
// window, as chat apps do, step_quits ends it.
static void quit_app(struct view *v) {
    pid_t pid = view_pid(v), sid = pid > 0 ? getsid(pid) : -1;
    struct view *w, *tmp;
    bool any = false;
    wl_list_for_each_safe(w, tmp, &views, link) {
        if (is_popup(w) || !w->surface || view_pid(w) != pid || strcmp(w->app, v->app)) continue;   // web apps share the browser
        if (w->xdg ? w->xdg->toplevel->parent != NULL : w->x->parent != NULL) continue;     // goes with its parent
        close_view(w);
        any = true;
    }
    if (!any) close_view(v);
    for (int i = 0; i < num_started; i++) if (started[i].sid == sid) started[i].quit_at = now_ms() | 1;
}

static void end_session(pid_t sid) {
    DIR *d = opendir("/proc");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        pid_t p = atoi(e->d_name);
        if (p > 1 && getsid(p) == sid) kill(p, SIGTERM);
    }
    if (d) closedir(d);
}

static void step_quits(uint32_t now) {
    for (int i = 0; i < num_started; i++) {
        struct started *s = &started[i];
        int32_t since = now - s->quit_at;
        if (!s->quit_at || since < 5000) continue;
        struct view *v;
        bool open = false;
        wl_list_for_each(v, &views, link) if (!is_popup(v) && v->surface && getsid(view_pid(v)) == s->sid) open = true;
        if (open) { if (since > 60000) s->quit_at = 0; continue; }      // asking to save, or it was called off
        end_session(s->sid);
        *s = started[--num_started];
        i--;
    }
}

static void launch(const char *id, uint64_t owner) {
    for (const char *c = id; *c; c++) if (*c == '/' || *c == '\n') return;
    struct wlr_xdg_activation_token_v1 *t = wlr_xdg_activation_token_v1_create(activation);
    const char *token = t ? wlr_xdg_activation_token_v1_get_name(t) : "";
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        if (fork()) _exit(0);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        if (xwayland) setenv("DISPLAY", xwayland->display_name, 1);
        setenv("ANYWIN_APP", id, 1);
        if (*token) setenv("XDG_ACTIVATION_TOKEN", token, 1);
        execlp("anywin-apps", "anywin-apps", "--launch", id, NULL);
        _exit(127);
    }
    if (pid <= 0) return;
    waitpid(pid, NULL, 0);
    // A program about to be ended may be the one that shows the new window: give it time to.
    for (int i = 0; i < num_started; i++) if (started[i].quit_at && !strcmp(started[i].id, id)) started[i].quit_at = now_ms() | 1;
    struct started *more = realloc(started, (num_started + 1) * sizeof *more);
    if (!more) return;
    started = more;
    started[num_started] = (struct started){.sid = pid, .at = now_ms(), .owner = owner};
    snprintf(started[num_started].token, sizeof started->token, "%s", token);
    snprintf(started[num_started++].id, sizeof started->id, "%s", id);
}

static void attach(struct view *v, int who) {
    if (v->owner != net_device(who)) {
        for (int i = 0; i < VIEWERS; i++) if (viewers[i].focus == v) viewers[i].focus = NULL;
        if (focused == v) { release_all(); set_focus(NULL); }
        v->owner = net_device(who);
        struct view *d;             // its dialogs come along
        wl_list_for_each(d, &views, link)
            if (d->xdg && d->kind == TOP && d->surface && d->xdg->toplevel->parent && by_surface(d->xdg->toplevel->parent->base->surface) == v) attach(d, who);
        v->covered = false;
    }
    v->hidden = false;
    v->key = v->force = true;
    tell(v);
    tell_id(who, 'F', v->id);
}

static bool belongs(struct view *v, const char *id) {
    if (is_popup(v) || !v->surface) return false;
    const char *a = v->xdg ? v->xdg->toplevel->app_id : v->x->class;
    return !strcmp(v->app, id) || (!v->app[0] && a && !strcasecmp(a, id));
}
// Show the app's windows if it has any, the newest in front; otherwise start it. Windows in use on another device
// stay there, unless there are no others.
static void open_app(const char *id, int who) {
    struct view *v, *found = NULL, *away = NULL;
    wl_list_for_each(v, &views, link) {
        if (!belongs(v, id)) continue;
        int on = v->hidden ? -1 : viewer_of(v);
        if (on >= 0 && on != who) { if (!away) away = v; continue; }
        if (!found) found = v;
        if (on < 0) attach(v, who);
    }
    if (!found && away) {
        wl_list_for_each(v, &views, link) if (v != away && belongs(v, id)) attach(v, who);
        found = away;
    }
    if (found) attach(found, who);
    else launch(id, net_device(who));
}

// ---------- messages from the viewer ----------

struct rd { const uint8_t *p; size_t n; bool bad; };
static void rd(struct rd *r, void *d, size_t n) {
    if (r->n < n) { r->bad = true; memset(d, 0, n); return; }
    memcpy(d, r->p, n);
    r->p += n; r->n -= n;
}
static uint8_t r8(struct rd *r) { uint8_t v; rd(r, &v, 1); return v; }
static uint16_t r16(struct rd *r) { uint16_t v; rd(r, &v, 2); return v; }
static uint32_t r32(struct rd *r) { uint32_t v; rd(r, &v, 4); return v; }
static float rf(struct rd *r) { float v; rd(r, &v, 4); return isfinite(v) ? v : 0; }
static char *rstr(struct rd *r, char *d, size_t cap) {
    size_t n = r->n < cap - 1 ? r->n : cap - 1;
    memcpy(d, r->p, n);
    d[n] = 0;
    return d;
}

// The installed apps, for viewers that can't ask over SSH. Nothing but the checksum if the viewer has this list already.
struct list_read { Buf b; struct wl_event_source *src; pid_t pid; uint32_t have; int who; uint64_t device; };
static int on_list(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct list_read *r = data;
    char tmp[65536];
    ssize_t n = read(fd, tmp, sizeof tmp);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n > 0 && r->b.len + n <= 32u << 20) { buf_add(&r->b, tmp, n); return 0; }
    if (n == 0 && r->b.len > 10) {
        uint32_t crc = crc32(0, r->b.p + 10, r->b.len - 10);       // without gzip's header, which has the time
        buf32(&msg, crc);
        if (crc != r->have) buf_add(&msg, r->b.p, r->b.len);
        net_send(net_device(r->who) == r->device ? r->who : -1, 'A', &msg);
    }
    wl_event_source_remove(r->src);
    close(fd);
    waitpid(r->pid, NULL, 0);
    free(r->b.p);
    free(r);
    return 0;
}
static void list_apps(int who, uint32_t have) {
    int fd[2];
    if (pipe2(fd, O_CLOEXEC) < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGPIPE, SIG_DFL);
        dup2(fd[1], 1);
        execlp("anywin-apps", "anywin-apps", "--list", NULL);
        _exit(127);
    }
    close(fd[1]);
    if (pid < 0) { close(fd[0]); return; }
    fcntl(fd[0], F_SETFL, O_NONBLOCK);
    struct list_read *r = calloc(1, sizeof *r);
    r->pid = pid;
    r->have = have;
    r->who = who;
    r->device = net_device(who);
    r->src = wl_event_loop_add_fd(loop, fd[0], WL_EVENT_READABLE, on_list, r);
}

static void set_active(int who) {
    if (active == who) return;
    release_all();
    active = who;
    audio_to(who);
    if (who < 0) { set_focus(NULL); return; }
    active_owner = net_device(who);
    cursor_hash = 0;
    if (!cursor_surface) send_cursor();
}
// There is one keyboard for all: it goes to the window of whoever types.
static bool take_keyboard(int who) {
    set_active(who);
    if (focused != viewers[who].focus) { release_all(); set_focus(viewers[who].focus); }
    return focused;
}

static void on_message(int who, uint8_t type, const uint8_t *p, size_t n) {
    struct rd r = {p, n, false};
    struct viewer *me = &viewers[who];
    char s[256];
    if (type == 'O') { set_active(who); open_app(rstr(&r, s, sizeof s), who); return; }
    if (type == 'N') { set_active(who); launch(rstr(&r, s, sizeof s), net_device(who)); return; }
    if (type == 't') { if (n <= MAX_CLIP) set_clipboard(p, n); return; }
    if (type == 'k') {
        me->input = r32(&r);
        uint32_t code = r32(&r);
        bool down = r8(&r);
        if (r.bad || !code || code >= 248 || (!down && who != active)) return;
        if (!down || take_keyboard(who)) key(code, down);
        return;
    }
    if (type == 'u') { if (who == active) release_all(); return; }
    if (type == 'a') { list_apps(who, r32(&r)); return; }
    if (type == 'V') {                              // what the viewer can do
        struct view *w;
        me->half = r8(&r) & 1;
        wl_list_for_each(w, &views, link) if (w->owner == net_device(who)) w->key = true;
        return;
    }
    if (type == 'L') {                              // Caps Lock state
        if (who != active) return;
        xkb_mod_mask_t caps = 1u << keyboard.mod_indexes[1];
        xkb_mod_mask_t locked = r8(&r) ? keyboard.modifiers.locked | caps : keyboard.modifiers.locked & ~caps;
        wlr_keyboard_notify_modifiers(&keyboard, keyboard.modifiers.depressed, 0, locked, 0);
        return;
    }
    uint32_t id = r32(&r);
    if (type == 'f' && !id) { me->focus = NULL; if (who == active) { release_all(); set_focus(NULL); } return; }
    if (type == 'l') { if (!held && who == active) wlr_seat_pointer_notify_clear_focus(seat); return; }
    struct view *v = by_id(id);
    if (!v || r.bad || !v->surface) return;
    // What is shown elsewhere can only be fetched or closed.
    if (type != 'A' && type != 'X' && viewer_of(v) != who) return;
    switch (type) {
    case 'f': if (!is_popup(v)) { me->focus = v; take_keyboard(who); } break;
    case 'K': v->key = true; break;
    case 'X':
        if (is_popup(v)) break;
        if (r8(&r)) quit_app(v); else close_view(v);
        break;
    case 'A': if (!is_popup(v)) { set_active(who); attach(v, who); } break;
    case 'H':
        v->hidden = true;
        if (me->focus == v) me->focus = NULL;
        if (focused == v) { release_all(); set_focus(NULL); }
        tell(v);
        break;
    case 'v': {
        bool covered = !r8(&r);
        if (v->covered && !covered) v->force = true;
        v->covered = covered;
        break;
    }
    case 'R': {
        int w = r16(&r), h = r16(&r), sc = r16(&r);
        struct wlr_box b = {(int32_t)r32(&r), (int32_t)r32(&r), (int32_t)r32(&r), (int32_t)r32(&r)};
        if (r.bad || is_popup(v) || w < 1 || h < 1 || w > 8192 || h > 8192) break;
        v->bounds = b;
        screen.width = b.width; screen.height = b.height;
        float scale = sc / 120.f;
        if (scale >= 0.5 && scale <= 4 && scale != v->scale) { v->scale = scale; v->force = true; }
        if (w == v->w && h == v->h) break;
        v->w = w; v->h = h;
        if (v->xdg) wlr_xdg_toplevel_set_size(v->xdg->toplevel, w, h);
        else wlr_xwayland_surface_configure(v->x, 0, 0, w, h);
        break;
    }
    case 'p': { float x = rf(&r), y = rf(&r); if (who == active || !buttons) point(v, x, y); break; }
    case 'b': {
        float x = rf(&r), y = rf(&r);
        uint32_t b = r16(&r);
        bool down = r8(&r);
        me->input = r32(&r);
        if (down) set_active(who);
        if (!r.bad && who == active && b >= 0x110 && b <= 0x117) press(v, x, y, b, down);
        break;
    }
    case 's': {
        float x = rf(&r), y = rf(&r), dx = rf(&r), dy = rf(&r);
        int16_t ax = r16(&r), ay = r16(&r);
        uint8_t flags = r8(&r);
        me->input = r32(&r);
        set_active(who);
        if (!r.bad) scroll(v, x, y, dx, dy, ax, ay, flags);
        break;
    }
    }
}

static void on_connected(int who) {
    struct view *v;
    char name[128] = "Linux";
    fprintf(stderr, "anywin: viewer connected (%d)\n", who);
    viewers[who] = (struct viewer){0};
    gethostname(name, sizeof name - 1);
    buf_str(&msg, "linux"); buf_str(&msg, name);
    net_send(who, 'I', &msg);
    if (active < 0) set_active(who);
    wl_list_for_each_reverse(v, &views, link) {
        if (!v->surface || is_popup(v)) continue;
        if (viewer_of(v) == who) { v->covered = false; v->key = v->force = true; }
        tell(v);                                    // the others may now see that it is in use
    }
    wl_list_for_each_reverse(v, &views, link) if (v->surface && is_popup(v) && viewer_of(v) == who) { v->key = v->force = true; tell(v); }
    net_send(who, 'S', &msg);
    if (who == active) { cursor_hash = 0; if (!cursor_surface) send_cursor(); }
}
static void on_disconnected(int who) {
    struct view *v;
    fprintf(stderr, "anywin: viewer gone (%d); apps keep running\n", who);
    viewers[who].focus = NULL;
    if (who == active) {
        int next = -1;
        wl_list_for_each(v, &views, link) if (next < 0 && v->surface && !v->hidden && !is_popup(v)) next = viewer_of(v);
        for (int i = 0; i < VIEWERS && next < 0; i++) if (net_up(i)) next = i;
        set_active(next);
    }
    wl_list_for_each(v, &views, link) if (v->surface && !is_popup(v)) tell(v);
}

// ---------- Wayland windows ----------

static void on_commit(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, commit);
    if (!v->xdg->initial_commit) {
        if (v->surface && v->kind == TOP && !v->hidden) {
            struct wlr_box g = geometry(v);
            if ((g.width != v->sent_w || g.height != v->sent_h) && g.width != v->w) tell(v);
        }
        return;
    }
    if (v->kind == TOP) {
        struct wlr_xdg_toplevel *t = v->xdg->toplevel;
        wlr_xdg_toplevel_set_wm_capabilities(t, WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
        wlr_xdg_toplevel_set_bounds(t, screen.width, screen.height);
        if (!t->parent) wlr_xdg_toplevel_set_tiled(t, WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT);
        wlr_xdg_toplevel_set_size(t, 0, 0);
    } else {
        int x, y;
        struct view *p = popup_parent(v, &x, &y);
        if (p && p->surface && p->bounds.width > 0) {
            struct wlr_box b = p->bounds, g = geometry(p);
            b.x += g.x; b.y += g.y;
            wlr_xdg_popup_unconstrain_from_box(v->xdg->popup, &b);
        }
        if (p) wlr_fractional_scale_v1_notify_scale(v->xdg->surface, p->scale);
        wlr_xdg_surface_schedule_configure(v->xdg);
    }
}
static void on_map(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, map); mapped(v, v->xdg ? v->xdg->surface : v->x->surface); }
static void on_unmap(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, unmap); unmapped(v); }
static void on_title(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, title); tell(v); }
static void on_app_id(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, app_id); tell(v); }
static void on_parent(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, parent); tell(v); }
static void on_maximize(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, maximize);
    if (v->xdg && v->xdg->initialized) wlr_xdg_surface_schedule_configure(v->xdg);
}
static void on_fullscreen(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, fullscreen);
    // The app fills its window; the window itself stays where AeroSpace put it.
    if (v->xdg && v->xdg->initialized) wlr_xdg_toplevel_set_fullscreen(v->xdg->toplevel, v->xdg->toplevel->requested.fullscreen);
    else if (v->x) wlr_xwayland_surface_set_fullscreen(v->x, v->x->fullscreen);
}
static void on_move(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, move); tell_id(viewer_of(v), 'M', v->id); }
static void on_reposition(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, reposition);
    int x, y;
    struct view *p = popup_parent(v, &x, &y);
    if (p && p->surface && p->bounds.width > 0) {
        struct wlr_box b = p->bounds, g = geometry(p);
        b.x += g.x; b.y += g.y;
        wlr_xdg_popup_unconstrain_from_box(v->xdg->popup, &b);
    }
}

static void on_xdg_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, destroy);
    struct wl_listener *all[] = {&v->commit, &v->map, &v->unmap, &v->destroy, &v->title, &v->app_id, &v->parent, &v->maximize, &v->fullscreen, &v->move, &v->reposition};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) if (all[i]->notify) wl_list_remove(&all[i]->link);
    free_view(v);
}

static struct view *watch_xdg(enum kind kind, struct wlr_xdg_surface *s) {
    struct view *v = new_view(kind);
    v->xdg = s;
    LISTEN(&s->surface->events.commit, &v->commit, on_commit);
    LISTEN(&s->surface->events.map, &v->map, on_map);
    LISTEN(&s->surface->events.unmap, &v->unmap, on_unmap);
    return v;
}
static void on_new_toplevel(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_xdg_toplevel *t = data;
    struct view *v = watch_xdg(TOP, t->base);
    LISTEN(&t->events.destroy, &v->destroy, on_xdg_destroy);
    LISTEN(&t->events.set_title, &v->title, on_title);
    LISTEN(&t->events.set_app_id, &v->app_id, on_app_id);
    LISTEN(&t->events.set_parent, &v->parent, on_parent);
    LISTEN(&t->events.request_maximize, &v->maximize, on_maximize);
    LISTEN(&t->events.request_fullscreen, &v->fullscreen, on_fullscreen);
    LISTEN(&t->events.request_move, &v->move, on_move);
}
static void on_new_popup(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_xdg_popup *p = data;
    struct view *v = watch_xdg(POPUP, p->base);
    LISTEN(&p->events.destroy, &v->destroy, on_xdg_destroy);
    LISTEN(&p->events.reposition, &v->reposition, on_reposition);
}

// The Mac draws the title bar.
static void on_decoration_mode(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_xdg_toplevel_decoration_v1 *d = data;
    if (d->toplevel->base->initialized) wlr_xdg_toplevel_decoration_v1_set_mode(d, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
struct deco { struct wlr_xdg_toplevel_decoration_v1 *d; struct wl_listener mode, commit, destroy; };
static void on_deco_mode(struct wl_listener *l, void *data) { on_decoration_mode(l, data); }
static void on_deco_commit(struct wl_listener *l, void *data) {
    (void)data;
    struct deco *c = wl_container_of(l, c, commit);
    if (c->d->toplevel->base->initial_commit) wlr_xdg_toplevel_decoration_v1_set_mode(c->d, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static void on_deco_destroy(struct wl_listener *l, void *data) {
    (void)data;
    struct deco *c = wl_container_of(l, c, destroy);
    wl_list_remove(&c->mode.link); wl_list_remove(&c->commit.link); wl_list_remove(&c->destroy.link);
    free(c);
}
static void on_new_decoration(struct wl_listener *l, void *data) {
    (void)l;
    struct deco *c = calloc(1, sizeof *c);
    c->d = data;
    LISTEN(&c->d->events.request_mode, &c->mode, on_deco_mode);
    LISTEN(&c->d->toplevel->base->surface->events.commit, &c->commit, on_deco_commit);
    LISTEN(&c->d->events.destroy, &c->destroy, on_deco_destroy);
    on_decoration_mode(NULL, c->d);
}

static void on_activate(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_xdg_activation_v1_request_activate_event *e = data;
    struct view *v;
    const char *token = wlr_xdg_activation_token_v1_get_name(e->token);
    wl_list_for_each(v, &views, link) {
        if (!v->xdg || v->xdg->surface != e->surface || is_popup(v)) continue;
        // The new window of something we started, even if a browser that was already running opened it.
        for (int i = 0; i < num_started; i++)
            if (!strcmp(started[i].token, token) && (int32_t)(v->born - started[i].at) >= 0 && strcmp(v->app, started[i].id)) {
                started[i].shown = true;
                snprintf(v->app, sizeof v->app, "%s", started[i].id);
                if (v->surface) tell(v);
            }
        if (v->surface) tell_id(viewer_of(v), 'F', v->id);
        return;
    }
}

// ---------- X11 windows ----------

static void on_x_associate(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, associate);
    LISTEN(&v->x->surface->events.map, &v->map, on_map);
    LISTEN(&v->x->surface->events.unmap, &v->unmap, on_unmap);
}
static void on_x_dissociate(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, dissociate);
    unmapped(v);
    wl_list_remove(&v->map.link);
    wl_list_remove(&v->unmap.link);
}
static void on_x_configure(struct wl_listener *l, void *data) {
    struct view *v = wl_container_of(l, v, configure);
    struct wlr_xwayland_surface_configure_event *e = data;
    if (v->kind == X11_MENU) wlr_xwayland_surface_configure(v->x, e->x, e->y, e->width, e->height);
    else wlr_xwayland_surface_configure(v->x, 0, 0, v->w ? v->w : e->width, v->h ? v->h : e->height);
}
static void on_x_geometry(struct wl_listener *l, void *d) { (void)d; struct view *v = wl_container_of(l, v, geometry); if (v->kind == X11_MENU) tell(v); }
static void on_x_destroy(struct wl_listener *l, void *d) {
    (void)d;
    struct view *v = wl_container_of(l, v, destroy);
    struct wl_listener *all[] = {&v->associate, &v->dissociate, &v->configure, &v->geometry, &v->destroy, &v->title, &v->app_id, &v->parent, &v->fullscreen, &v->move};
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) wl_list_remove(&all[i]->link);
    free_view(v);
}
static void on_x_new(struct wl_listener *l, void *data) {
    (void)l;
    struct wlr_xwayland_surface *x = data;
    struct view *v = new_view(x->override_redirect ? X11_MENU : X11);
    v->x = x;
    LISTEN(&x->events.associate, &v->associate, on_x_associate);
    LISTEN(&x->events.dissociate, &v->dissociate, on_x_dissociate);
    LISTEN(&x->events.request_configure, &v->configure, on_x_configure);
    LISTEN(&x->events.set_geometry, &v->geometry, on_x_geometry);
    LISTEN(&x->events.destroy, &v->destroy, on_x_destroy);
    LISTEN(&x->events.set_title, &v->title, on_title);
    LISTEN(&x->events.set_class, &v->app_id, on_app_id);
    LISTEN(&x->events.set_parent, &v->parent, on_parent);
    LISTEN(&x->events.request_fullscreen, &v->fullscreen, on_fullscreen);
    LISTEN(&x->events.request_move, &v->move, on_move);
}

// ---------- main ----------

static int on_socket(int fd, uint32_t mask, void *d) { (void)fd; (void)mask; (void)d; net_readable(); return 0; }
static int on_tick(int fd, uint32_t mask, void *d) {
    (void)mask; (void)d;
    uint64_t n;
    static int part;
    if (read(fd, &n, 8) != 8) return 0;
    net_tick();
    stop_scroll();
    if (++part % 4) return 0;           // pictures at 60 a second
    uint32_t now = now_ms();
    struct view *v, *tmp;
    wl_list_for_each_safe(v, tmp, &views, link) step(v, now);
    step_cursor();
    step_quits(now);
    return 0;
}
static int on_signal(int sig, void *d) { (void)sig; (void)d; wl_display_terminate(display); return 0; }

static const struct wlr_keyboard_impl keyboard_impl = {.name = "anywin"};
static const struct net_handler handler = {on_connected, on_disconnected, on_message};

static struct wl_listener l_toplevel, l_popup, l_deco, l_activate, l_cursor, l_shape, l_sel, l_req_sel, l_req_prim, l_drag, l_key, l_mods, l_x;

int main(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime) { fprintf(stderr, "anywin: no XDG_RUNTIME_DIR\n"); return 1; }
    snprintf(config_dir, sizeof config_dir, "%s/anywin", runtime);
    mkdir(config_dir, 0700);
    signal(SIGPIPE, SIG_IGN);
    wlr_log_init(getenv("ANYWIN_DEBUG") ? WLR_DEBUG : WLR_ERROR, NULL);
    setenv("WLR_RENDERER", "gles2", 0);

    char addr[64];
    const char *forced = getenv("ANYWIN_ADDRESS");
    if (forced) snprintf(addr, sizeof addr, "%s", forced);
    else if (!net_tailscale_address(addr, sizeof addr)) { fprintf(stderr, "anywin: no Tailscale address\n"); return 1; }

    display = wl_display_create();
    loop = wl_display_get_event_loop(display);
    wl_list_init(&views);
    backend = wlr_headless_backend_create(loop);
    renderer = backend ? wlr_renderer_autocreate(backend) : NULL;
    allocator = renderer ? wlr_allocator_autocreate(backend, renderer) : NULL;
    if (!allocator) { fprintf(stderr, "anywin: can't use the GPU\n"); return 1; }
    format = wlr_drm_format_set_get(renderer->WLR_PRIVATE.impl->get_render_formats(renderer), DRM_FORMAT_ARGB8888);
    if (!format) { fprintf(stderr, "anywin: the GPU can't draw ARGB8888\n"); return 1; }
    wlr_renderer_init_wl_display(renderer, display);
    if (renderer->features.timeline && wlr_renderer_get_drm_fd(renderer) >= 0)
        wlr_linux_drm_syncobj_manager_v1_create(display, 1, wlr_renderer_get_drm_fd(renderer));

    compositor = wlr_compositor_create(display, 6, renderer);
    wlr_subcompositor_create(display);
    wlr_data_device_manager_create(display);
    wlr_primary_selection_v1_device_manager_create(display);
    wlr_viewporter_create(display);
    wlr_single_pixel_buffer_manager_v1_create(display);
    wlr_fractional_scale_manager_v1_create(display, 1);

    output = wlr_headless_add_output(backend, 3840, 2160);      // only so that apps see a screen
    wlr_output_init_render(output, allocator, renderer);
    struct wlr_output_layout *layout = wlr_output_layout_create(display);
    wlr_xdg_output_manager_v1_create(display, layout);

    struct wlr_xdg_shell *shell = wlr_xdg_shell_create(display, 6);
    LISTEN(&shell->events.new_toplevel, &l_toplevel, on_new_toplevel);
    LISTEN(&shell->events.new_popup, &l_popup, on_new_popup);
    struct wlr_xdg_decoration_manager_v1 *deco = wlr_xdg_decoration_manager_v1_create(display);
    LISTEN(&deco->events.new_toplevel_decoration, &l_deco, on_new_decoration);
    wlr_server_decoration_manager_set_default_mode(wlr_server_decoration_manager_create(display), WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
    activation = wlr_xdg_activation_v1_create(display);
    LISTEN(&activation->events.request_activate, &l_activate, on_activate);

    seat = wlr_seat_create(display, "seat0");
    wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    wlr_keyboard_init(&keyboard, &keyboard_impl, "anywin");
    struct xkb_context *xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *map = xkb_keymap_new_from_names(xkb, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);     // XKB_DEFAULT_LAYOUT
    if (!map) { fprintf(stderr, "anywin: bad keyboard layout\n"); return 1; }
    wlr_keyboard_set_keymap(&keyboard, map);
    wlr_keyboard_set_repeat_info(&keyboard, 30, 400);
    LISTEN(&keyboard.events.key, &l_key, on_key);
    LISTEN(&keyboard.events.modifiers, &l_mods, on_modifiers);
    wlr_seat_set_keyboard(seat, &keyboard);
    LISTEN(&seat->events.request_set_cursor, &l_cursor, on_set_cursor);
    LISTEN(&seat->events.request_set_selection, &l_req_sel, on_request_selection);
    LISTEN(&seat->events.set_selection, &l_sel, on_selection);
    LISTEN(&seat->events.request_set_primary_selection, &l_req_prim, on_request_primary);
    LISTEN(&seat->events.request_start_drag, &l_drag, on_request_drag);
    struct wlr_cursor_shape_manager_v1 *shape = wlr_cursor_shape_manager_v1_create(display, 1);
    LISTEN(&shape->events.request_set_shape, &l_shape, on_cursor_shape);

    const char *sock = wl_display_add_socket_auto(display);
    if (!sock || !wlr_backend_start(backend)) { fprintf(stderr, "anywin: can't start\n"); return 1; }
    struct wlr_output_state st;
    wlr_output_state_init(&st);
    wlr_output_state_set_enabled(&st, true);
    wlr_output_state_set_custom_mode(&st, 3840, 2160, 60000);
    wlr_output_commit_state(output, &st);
    wlr_output_state_finish(&st);
    wlr_output_layout_add_auto(layout, output);
    setenv("WAYLAND_DISPLAY", sock, 1);

    xwayland = wlr_xwayland_create(display, compositor, true);
    if (xwayland) {
        LISTEN(&xwayland->events.new_surface, &l_x, on_x_new);
        wlr_xwayland_set_seat(xwayland, seat);
        setenv("DISPLAY", xwayland->display_name, 1);
    } else unsetenv("DISPLAY");

    audio_start();
    uint64_t token;
    if (!net_key(&token)) { fprintf(stderr, "anywin: can't keep a key\n"); return 1; }
    int fd = net_start(addr, PORT, token, &handler);
    if (fd < 0) return 1;
    wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, on_socket, NULL);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct itimerspec every = {{0, 4166667}, {0, 4166667}};
    timerfd_settime(timer, 0, &every, NULL);
    wl_event_loop_add_fd(loop, timer, WL_EVENT_READABLE, on_tick, NULL);
    wl_event_loop_add_signal(loop, SIGTERM, on_signal, NULL);
    wl_event_loop_add_signal(loop, SIGINT, on_signal, NULL);

    // The viewer reads this over SSH: that login is what lets it in.
    char path[300], tmp[310];
    snprintf(path, sizeof path, "%s/info", config_dir);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int f = open(tmp, O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
    dprintf(f, "%s %d %016lx %s\n", addr, PORT, token, sock);
    close(f);
    rename(tmp, path);
    fprintf(stderr, "anywin: ready on %s:%d, WAYLAND_DISPLAY=%s DISPLAY=%s\n", addr, PORT, sock, xwayland ? xwayland->display_name : "");

    wl_display_run(display);
    unlink(path);
    wl_display_destroy_clients(display);
    audio_stop();
    return 0;
}
