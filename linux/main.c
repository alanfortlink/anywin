// AnyWin on Linux: windows of other computers as windows here. Menus are drawn inside the window they belong to.
#include "app.h"
#include "decode.h"
#include <gdk/wayland/gdkwayland.h>
#include <glib-unix.h>
#include <libavcodec/avcodec.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <zlib.h>

struct popup { uint32_t id; int x, y, w, h; GdkTexture *tex; int pw, ph; };
struct win {
    uint32_t id;
    struct computer *c;
    char *title, *app;
    bool dialog, visible, dimmed;
    GtkWidget *window, *view, *badge;
    GdkTexture *tex;
    int w, h, pw, ph;               // of the picture
    GPtrArray *popups;              // the newest on top
    uint8_t sent[24];               // the size last told
    double told;
    guint tell_later;
    uint32_t held;                  // the window or menu a button was pressed in
    int buttons;
    double px, py;                  // the pointer, in the view
    guint coast;
    double vx, vy, scrolled;
};

GtkApplication *gtk;
static GHashTable *wins;            // id: struct win
static struct win *focused;
static uint64_t device;
static bool locked, caps;
static uint32_t input_no;
static GHashTable *keys;            // evdev codes that are down
static double expecting;
static GdkCursor *cursor;
static bool debug;
static guint frames;

static void put32(GByteArray *b, uint32_t v) { g_byte_array_append(b, (uint8_t *)&v, 4); }
static void put16(GByteArray *b, int v) { uint16_t x = v; g_byte_array_append(b, (uint8_t *)&x, 2); }
static void put8(GByteArray *b, uint8_t v) { g_byte_array_append(b, &v, 1); }
static void putf(GByteArray *b, float v) { g_byte_array_append(b, (uint8_t *)&v, 4); }
static GByteArray *about(uint32_t id) { GByteArray *b = g_byte_array_new(); put32(b, id & 0xffffff); return b; }
static void send_to(uint32_t id, char type, GByteArray *b) {
    struct computer *c = computer_of(id);
    if (c) link_send(c->link, type, b->data, b->len);
    g_byte_array_free(b, TRUE);
}
static void send_id(char type, uint32_t id) { send_to(id, type, about(id)); }

struct rd { const uint8_t *p; size_t n; };
static uint32_t r32(struct rd *r) { uint32_t v = 0; if (r->n >= 4) { memcpy(&v, r->p, 4); r->p += 4; r->n -= 4; } else r->n = 0; return v; }
static int r16(struct rd *r) { uint16_t v = 0; if (r->n >= 2) { memcpy(&v, r->p, 2); r->p += 2; r->n -= 2; } else r->n = 0; return v; }
static uint8_t r8(struct rd *r) { if (!r->n) return 0; r->n--; return *r->p++; }
static char *rstr(struct rd *r) {
    size_t n = r32(r);
    n = MIN(n, r->n);
    char *s = g_utf8_make_valid((const char *)r->p, n);
    r->p += n; r->n -= n;
    return s;
}

// ---------- pictures: decoded on a thread of their own ----------

static GAsyncQueue *pictures;
static GMutex hold_lock;
static GCond hold_cond;
static double acted_at;
static void acted(void) { g_mutex_lock(&hold_lock); acted_at = now_ms(); g_cond_signal(&hold_cond); g_mutex_unlock(&hold_lock); }

struct job { struct computer *c; struct picture *p; uint32_t drop; double at; };
struct shown { uint32_t id; GdkTexture *t; bool failed; int w, h, pw, ph; };

void arrived(struct computer *c, struct picture *p) {
    struct job *j = g_new0(struct job, 1);
    j->c = c; j->p = p; j->at = now_ms();
    g_async_queue_push(pictures, j);
}
static void forget_pictures(uint32_t id) { struct job *j = g_new0(struct job, 1); j->drop = id; g_async_queue_push(pictures, j); }

static gboolean put_up(void *u) {
    struct shown *s = u;
    struct win *w = g_hash_table_lookup(wins, GUINT_TO_POINTER(s->id));
    if (s->failed) { if (w) send_id('K', s->id); }
    else if (w) {
        g_clear_object(&w->tex);
        w->tex = g_steal_pointer(&s->t);
        w->w = s->w; w->h = s->h; w->pw = s->pw; w->ph = s->ph;
        frames++;
        gtk_widget_queue_draw(w->view);
    } else {
        GHashTableIter it;
        void *v;
        g_hash_table_iter_init(&it, wins);
        while (g_hash_table_iter_next(&it, NULL, &v)) for (guint i = 0; i < ((struct win *)v)->popups->len; i++) {
            struct popup *p = ((struct win *)v)->popups->pdata[i];
            if (p->id != s->id) continue;
            g_clear_object(&p->tex);
            p->tex = g_steal_pointer(&s->t);
            p->pw = s->w; p->ph = s->h;
            gtk_widget_queue_draw(((struct win *)v)->view);
        }
    }
    g_clear_object(&s->t);
    g_free(s);
    return G_SOURCE_REMOVE;
}
static void *decode_all(void *u) {
    (void)u;
    GHashTable *all = g_hash_table_new_full(NULL, NULL, NULL, (GDestroyNotify)decoder_free), *asked = g_hash_table_new_full(NULL, NULL, NULL, g_free);
    for (;;) {
        struct job *j = g_async_queue_pop(pictures);
        if (j->drop) { g_hash_table_remove(all, GUINT_TO_POINTER(j->drop)); g_free(j); continue; }
        // While sound plays, pictures wait for it, so lips match. Not just after a key, click or scroll: then speed matters more.
        // Apps show a picture later than they play its sound, and a picture takes longer to get here: 80 ms or so.
        double d = MIN(sound_delay(j->c->sound) - 80, 500);
        if (d >= 25) {
            g_mutex_lock(&hold_lock);
            double left;
            while (now_ms() - acted_at > 2000 && (left = j->at + d - now_ms()) > 0) g_cond_wait_until(&hold_cond, &hold_lock, g_get_monotonic_time() + left * 1000);
            g_mutex_unlock(&hold_lock);
        }
        struct picture *p = j->p;
        struct shown *s = g_new0(struct shown, 1);
        *s = (struct shown){.id = p->win, .w = p->w, .h = p->h, .pw = p->pw, .ph = p->ph};
        void *k = GUINT_TO_POINTER(p->win);
        if (p->type == 1) s->t = popup_texture(p);
        else {
            Decoder *x = g_hash_table_lookup(all, k);
            if (!x) g_hash_table_insert(all, k, x = decoder_new());
            s->t = decoder_run(x, p);
            double *at = g_hash_table_lookup(asked, k);
            if (!s->t && (!at || now_ms() - *at > 800)) { at = g_new(double, 1); *at = now_ms(); g_hash_table_insert(asked, k, at); s->failed = true; }
        }
        if (s->t || s->failed) g_idle_add_full(GDK_PRIORITY_REDRAW - 5, put_up, s, NULL); else g_free(s);
        picture_free(p);
        g_free(j);
    }
    return NULL;
}

// ---------- the view ----------

typedef struct { GtkWidget parent; struct win *w; } View;
typedef struct { GtkWidgetClass parent; } ViewClass;
G_DEFINE_TYPE(View, view, GTK_TYPE_WIDGET)

static double scale_of(struct win *w) {
    GtkNative *n = gtk_widget_get_native(w->view);
    GdkSurface *s = n ? gtk_native_get_surface(n) : NULL;
    return s ? gdk_surface_get_scale(s) : 1;
}
static void view_snapshot(GtkWidget *me, GtkSnapshot *s) {
    struct win *w = ((View *)me)->w;
    if (!w) return;
    double k = scale_of(w);
    gtk_snapshot_append_color(s, &(GdkRGBA){0.07, 0.07, 0.07, 1}, &GRAPHENE_RECT_INIT(0, 0, gtk_widget_get_width(me), gtk_widget_get_height(me)));
    if (w->dimmed) gtk_snapshot_push_opacity(s, 0.45);
    if (w->tex) {
        gtk_snapshot_push_clip(s, &GRAPHENE_RECT_INIT(0, 0, w->w / k, w->h / k));
        gtk_snapshot_append_texture(s, w->tex, &GRAPHENE_RECT_INIT(0, 0, w->pw / k, w->ph / k));
        gtk_snapshot_pop(s);
    }
    for (guint i = 0; i < w->popups->len; i++) {
        struct popup *p = w->popups->pdata[i];
        if (p->tex) gtk_snapshot_append_texture(s, p->tex, &GRAPHENE_RECT_INIT(p->x, p->y, p->pw / k, p->ph / k));
    }
    if (w->dimmed) gtk_snapshot_pop(s);
}

// Tells the server our size and scale. Menus have to fit in the window.
static void tell_size(struct win *w, bool force) {
    int ww = gtk_widget_get_width(w->view), hh = gtk_widget_get_height(w->view);
    if (ww < 2 || hh < 2) return;
    GByteArray *b = about(w->id);
    put16(b, ww); put16(b, hh); put16(b, lround(scale_of(w) * 120));
    put32(b, 0); put32(b, 0); put32(b, ww); put32(b, hh);
    if (!force && !memcmp(b->data + 4, w->sent, 22)) { g_byte_array_free(b, TRUE); return; }
    memcpy(w->sent, b->data + 4, 22);
    w->told = now_ms();
    send_to(w->id, 'R', b);
}
static gboolean tell_now(void *u) { struct win *w = u; w->tell_later = 0; tell_size(w, false); return G_SOURCE_REMOVE; }
static void tell_soon(struct win *w) { if (!w->tell_later) w->tell_later = g_timeout_add(CLAMP(50 - (now_ms() - w->told), 0, 50), tell_now, w); }
static void view_allocate(GtkWidget *me, int width, int height, int baseline) { (void)width; (void)height; (void)baseline; if (((View *)me)->w) tell_soon(((View *)me)->w); }
static void view_class_init(ViewClass *c) { GTK_WIDGET_CLASS(c)->snapshot = view_snapshot; GTK_WIDGET_CLASS(c)->size_allocate = view_allocate; }
static void view_init(View *v) { gtk_widget_set_hexpand(GTK_WIDGET(v), TRUE); gtk_widget_set_vexpand(GTK_WIDGET(v), TRUE); }

static void note(struct win *w, const char *s) { gtk_label_set_text(GTK_LABEL(w->badge), s); gtk_widget_set_visible(w->badge, *s); }

// ---------- mouse ----------

// The menu or window under the pointer, and where in it. A drag stays with the one it began in.
static uint32_t under(struct win *w, double *x, double *y) {
    for (int i = w->popups->len - 1; i >= 0; i--) {
        struct popup *p = w->popups->pdata[i];
        bool in = *x >= p->x && *y >= p->y && *x < p->x + p->w && *y < p->y + p->h;
        if (w->buttons ? p->id == w->held : in) { *x -= p->x; *y -= p->y; return p->id; }
    }
    return w->id;
}
static void send_scroll(struct win *w, double dx, double dy, int ax, int ay, int flags) {
    double x = w->px, y = w->py;
    uint32_t id = under(w, &x, &y);
    acted();
    GByteArray *b = about(id);
    putf(b, x); putf(b, y); putf(b, dx); putf(b, dy); put16(b, ax); put16(b, ay); put8(b, flags); put32(b, ++input_no);
    send_to(id, 's', b);
}
// Apps on Linux coast by themselves when the fingers leave. On a Mac that is up to us.
static gboolean coast(void *u) {
    struct win *w = u;
    w->vx *= 0.95; w->vy *= 0.95;
    if (hypot(w->vx, w->vy) < 0.3) { w->coast = 0; return G_SOURCE_REMOVE; }
    send_scroll(w, w->vx, w->vy, 0, 0, 1);
    return G_SOURCE_CONTINUE;
}
static gboolean on_event(GtkEventControllerLegacy *l, GdkEvent *e, void *u) {
    (void)l;
    struct win *w = u;
    GdkEventType t = gdk_event_get_event_type(e);
    double x, y;
    if (t != GDK_BUTTON_PRESS && t != GDK_BUTTON_RELEASE && t != GDK_MOTION_NOTIFY && t != GDK_ENTER_NOTIFY && t != GDK_SCROLL && t != GDK_LEAVE_NOTIFY) return FALSE;
    if (t == GDK_LEAVE_NOTIFY) { if (!w->buttons) link_send(w->c->link, 'l', NULL, 0); return FALSE; }
    if (t != GDK_SCROLL && gdk_event_get_position(e, &x, &y)) {         // in the surface, which can have a border
        GtkNative *n = gtk_widget_get_native(w->view);
        double tx, ty;
        graphene_point_t p;
        gtk_native_get_surface_transform(n, &tx, &ty);
        if (!gtk_widget_compute_point(GTK_WIDGET(n), w->view, &GRAPHENE_POINT_INIT(x - tx, y - ty), &p)) return FALSE;
        w->px = p.x; w->py = p.y;
    }
    x = w->px; y = w->py;
    if (t == GDK_SCROLL) {
        double dx = 0, dy = 0;
        GdkScrollDirection d = gdk_scroll_event_get_direction(e);
        if (w->coast) { g_source_remove(w->coast); w->coast = 0; }
        if (gdk_scroll_event_is_stop(e)) {
            send_scroll(w, 0, 0, 0, 0, 3);
            if (w->c->mac && now_ms() - w->scrolled < 60 && hypot(w->vx, w->vy) > 2) w->coast = g_timeout_add(16, coast, w);
            w->scrolled = 0;
            return TRUE;
        }
        if (d == GDK_SCROLL_SMOOTH) gdk_scroll_event_get_deltas(e, &dx, &dy);
        else { dx = d == GDK_SCROLL_RIGHT ? 1 : d == GDK_SCROLL_LEFT ? -1 : 0; dy = d == GDK_SCROLL_DOWN ? 1 : d == GDK_SCROLL_UP ? -1 : 0; }
        if (gdk_scroll_event_get_unit(e) == GDK_SCROLL_UNIT_SURFACE) {
            double dt = CLAMP(now_ms() - w->scrolled, 4, 100), k = w->scrolled ? 0.5 : 1;
            w->vx = w->vx * (1 - k) + dx * 16 / dt * k; w->vy = w->vy * (1 - k) + dy * 16 / dt * k;
            w->scrolled = now_ms();
            send_scroll(w, dx, dy, 0, 0, 1);
        } else send_scroll(w, dx * 15, dy * 15, lround(dx * 120), lround(dy * 120), 0);
        return TRUE;
    }
    if (t == GDK_BUTTON_PRESS || t == GDK_BUTTON_RELEASE) {
        static const int codes[] = {0, 0x110, 0x112, 0x111, 0, 0, 0, 0, 0x113, 0x114};
        guint n = gdk_button_event_get_button(e);
        if (n >= G_N_ELEMENTS(codes) || !codes[n]) return TRUE;
        bool down = t == GDK_BUTTON_PRESS;
        uint32_t id = under(w, &x, &y);
        if (down && !w->buttons) w->held = id;
        w->buttons = MAX(0, w->buttons + (down ? 1 : -1));
        acted();
        GByteArray *b = about(id);
        putf(b, x); putf(b, y); put16(b, codes[n]); put8(b, down); put32(b, down ? ++input_no : input_no);
        send_to(id, 'b', b);
        return TRUE;
    }
    uint32_t id = under(w, &x, &y);
    GByteArray *b = about(id);
    putf(b, x); putf(b, y);
    send_to(id, 'p', b);
    return FALSE;
}

// ---------- keyboard ----------

static void send_key(uint32_t code, bool down) {
    if (!focused) return;
    GByteArray *b = g_byte_array_new();
    put32(b, down ? ++input_no : input_no); put32(b, code); put8(b, down);
    if (down) acted();
    link_send(focused->c->link, 'k', b->data, b->len);
    g_byte_array_free(b, TRUE);
}
static void let_go(void) {
    GHashTableIter it;
    void *k;
    g_hash_table_iter_init(&it, keys);
    while (g_hash_table_iter_next(&it, &k, NULL)) send_key(GPOINTER_TO_UINT(k), false);
    g_hash_table_remove_all(keys);
}
static void lock_here(struct win *w) {
    GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(w->window));
    if (!s) return;
    if (locked) gdk_toplevel_inhibit_system_shortcuts(GDK_TOPLEVEL(s), NULL); else gdk_toplevel_restore_system_shortcuts(GDK_TOPLEVEL(s));
}
static void set_locked(bool on) {
    let_go();
    locked = on;
    GHashTableIter it;
    void *v;
    g_hash_table_iter_init(&it, wins);
    while (g_hash_table_iter_next(&it, NULL, &v)) { if (v == focused || !on) lock_here(v); if (!((struct win *)v)->dimmed) note(v, on ? " Keyboard locked " : ""); }
}
// Both ends name key positions, so any layout works. On a Mac, Alt is Command and Super is Option, as in macwin.
static bool a_key(uint32_t code, GdkModifierType st, bool down) {
    bool super = code == 125 || code == 126;
    if (!down) { if (g_hash_table_remove(keys, GUINT_TO_POINTER(code))) send_key(code, false); return true; }
    if (g_hash_table_contains(keys, GUINT_TO_POINTER(code))) return true;       // the server repeats keys itself
    GdkModifierType all = GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK;
    if ((st & all) == all && code == 44) { set_locked(!locked); return true; }                  // Ctrl+Alt+Shift+Z
    // Super is this computer's own, unless the keyboard is locked to the server.
    if (!locked && (super || st & GDK_SUPER_MASK)) return true;
    bool on = st & GDK_LOCK_MASK;
    if (on != caps && focused) { uint8_t v = caps = on; link_send(focused->c->link, 'L', &v, 1); }
    g_hash_table_add(keys, GUINT_TO_POINTER(code));
    send_key(code, true);
    return true;
}
static gboolean on_press(GtkEventControllerKey *k, guint val, guint code, GdkModifierType st, void *u) { (void)k; (void)val; (void)u; return a_key(code - 8, st, true); }
static void on_release(GtkEventControllerKey *k, guint val, guint code, GdkModifierType st, void *u) { (void)k; (void)val; (void)u; a_key(code - 8, st, false); }

// ---------- clipboard ----------

static GHashTable *has_clip;        // computers that have what is on the clipboard now
static void on_text(GObject *o, GAsyncResult *r, void *u) {
    char *s = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(o), r, NULL);
    struct computer *c = u;
    if (s && *s && strlen(s) < 4 << 20 && g_ptr_array_find(computers, c, NULL)) link_send(c->link, 't', s, strlen(s));
    g_free(s);
}
static void share_clipboard(void) {
    GdkClipboard *cb = gdk_display_get_clipboard(gdk_display_get_default());
    if (!focused || !focused->c->up || !g_hash_table_add(has_clip, focused->c)) return;
    GdkContentFormats *f = gdk_clipboard_get_formats(cb);
    if (gdk_content_formats_contain_mime_type(f, "x-kde-passwordManagerHint")) return;      // not to be passed on
    if (gdk_content_formats_contain_gtype(f, G_TYPE_STRING) || gdk_content_formats_contain_mime_type(f, "text/plain;charset=utf-8") || gdk_content_formats_contain_mime_type(f, "text/plain"))
        gdk_clipboard_read_text_async(cb, NULL, on_text, focused->c);
}
static void on_clipboard(GdkClipboard *cb, void *u) {
    (void)u;
    if (gdk_clipboard_is_local(cb)) return;         // we put it there
    g_hash_table_remove_all(has_clip);
    share_clipboard();
}

// ---------- windows ----------

static void set_focus(struct win *w) {
    if (focused == w) return;
    if (focused) {
        let_go();
        GByteArray *b = g_byte_array_new();
        put32(b, 0);
        link_send(focused->c->link, 'f', b->data, b->len);
        g_byte_array_free(b, TRUE);
    }
    focused = w;
    caps = false;
    if (!w) return;
    share_clipboard();
    send_id('f', w->id);
    if (locked) lock_here(w);
}
static void on_active(GObject *o, GParamSpec *p, void *u) {
    (void)p;
    if (gtk_window_is_active(GTK_WINDOW(o))) set_focus(u); else if (focused == u) set_focus(NULL);
}
static void check_visible(struct win *w, bool force) {
    bool seen = !gtk_window_is_suspended(GTK_WINDOW(w->window));
    if (seen == w->visible && !force) return;
    w->visible = seen;
    GByteArray *b = about(w->id);
    put8(b, seen);
    send_to(w->id, 'v', b);
}
static void on_suspended(GObject *o, GParamSpec *p, void *u) { (void)o; (void)p; check_visible(u, false); }
static void on_scale(GObject *o, GParamSpec *p, void *u) { (void)o; (void)p; tell_soon(u); gtk_widget_queue_draw(((struct win *)u)->view); }
static void on_realize(GtkWidget *me, void *u) {
    struct win *w = u;
    GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(me));
    g_signal_connect(s, "notify::scale", G_CALLBACK(on_scale), w);
}
// Window rules can tell the windows apart by this. GTK puts its own there when it maps.
static void on_map(GtkWidget *me, void *u) {
    struct win *w = u;
    GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(me));
    if (GDK_IS_WAYLAND_TOPLEVEL(s)) { char *id = g_strconcat("anywin-", w->app, NULL); gdk_wayland_toplevel_set_application_id(GDK_TOPLEVEL(s), id); g_free(id); }
}
static void popup_free(void *p) { g_clear_object(&((struct popup *)p)->tex); g_free(p); }
static void close_window(uint32_t id) {
    struct win *w = g_hash_table_lookup(wins, GUINT_TO_POINTER(id));
    forget_pictures(id);
    if (!w) return;
    if (focused == w) { g_hash_table_remove_all(keys); focused = NULL; }
    if (w->tell_later) g_source_remove(w->tell_later);
    if (w->coast) g_source_remove(w->coast);
    g_hash_table_remove(wins, GUINT_TO_POINTER(id));
    ((View *)w->view)->w = NULL;
    GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(w->window));
    if (s) g_signal_handlers_disconnect_by_data(s, w);
    g_signal_handlers_disconnect_by_data(w->window, w);
    gtk_window_destroy(GTK_WINDOW(w->window));
    g_ptr_array_free(w->popups, TRUE);
    g_clear_object(&w->tex);
    g_free(w->title); g_free(w->app); g_free(w);
    maybe_quit();
}
void close_windows_of(struct computer *c) {
    GList *l = g_hash_table_get_values(wins);
    for (GList *i = l; i; i = i->next) if (((struct win *)i->data)->c == c) close_window(((struct win *)i->data)->id);
    g_list_free(l);
}
// Closing it leaves the app running there, and opening it again brings the window back.
static gboolean on_close(GtkWindow *me, void *u) {
    (void)me;
    struct win *w = u;
    if (w->dialog && w->c->up) {                    // the app is waiting for it, so really close it
        GByteArray *b = about(w->id);
        put8(b, 0);
        send_to(w->id, 'X', b);
        return TRUE;
    }
    send_id('H', w->id);
    close_window(w->id);
    return TRUE;
}
static struct win *new_window(struct computer *c, uint32_t id, uint32_t parent, bool dialog, int width, int height, const char *app) {
    struct win *w = g_new0(struct win, 1);
    w->id = id; w->c = c; w->dialog = dialog; w->app = g_strdup(app); w->visible = true;
    w->popups = g_ptr_array_new_with_free_func(popup_free);
    w->window = gtk_application_window_new(gtk);
    w->view = g_object_new(view_get_type(), NULL);
    ((View *)w->view)->w = w;
    w->badge = gtk_label_new("");
    gtk_widget_add_css_class(w->badge, "badge");
    gtk_widget_set_halign(w->badge, GTK_ALIGN_END); gtk_widget_set_valign(w->badge, GTK_ALIGN_START);
    gtk_widget_set_visible(w->badge, FALSE);
    gtk_widget_set_can_target(w->badge, FALSE);
    GtkWidget *over = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(over), w->view);
    gtk_overlay_add_overlay(GTK_OVERLAY(over), w->badge);
    gtk_window_set_child(GTK_WINDOW(w->window), over);
    gtk_window_set_default_size(GTK_WINDOW(w->window), CLAMP(width, 60, 3000), CLAMP(height, 40, 2000));
    // Tiling window managers draw their own borders; elsewhere a window needs a title bar.
    const char *desk = g_getenv("XDG_CURRENT_DESKTOP");
    gtk_window_set_decorated(GTK_WINDOW(w->window), desk && (strstr(desk, "GNOME") || strstr(desk, "KDE")));
    struct win *p = parent ? g_hash_table_lookup(wins, GUINT_TO_POINTER(parent)) : dialog && focused && focused->c == c ? focused : NULL;
    if (p) gtk_window_set_transient_for(GTK_WINDOW(w->window), GTK_WINDOW(p->window));
    if (dialog) { gtk_widget_set_size_request(w->view, width, height); gtk_window_set_resizable(GTK_WINDOW(w->window), FALSE); }        // so that it floats
    GtkEventController *k = gtk_event_controller_key_new(), *l = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(k, GTK_PHASE_CAPTURE);
    g_signal_connect(k, "key-pressed", G_CALLBACK(on_press), w);
    g_signal_connect(k, "key-released", G_CALLBACK(on_release), w);
    gtk_widget_add_controller(w->window, k);
    g_signal_connect(l, "event", G_CALLBACK(on_event), w);
    gtk_widget_add_controller(w->view, l);
    if (cursor) gtk_widget_set_cursor(w->view, cursor);
    g_signal_connect(w->window, "realize", G_CALLBACK(on_realize), w);
    g_signal_connect_after(w->window, "map", G_CALLBACK(on_map), w);
    g_signal_connect(w->window, "notify::is-active", G_CALLBACK(on_active), w);
    g_signal_connect(w->window, "notify::suspended", G_CALLBACK(on_suspended), w);
    g_signal_connect(w->window, "close-request", G_CALLBACK(on_close), w);
    g_hash_table_insert(wins, GUINT_TO_POINTER(id), w);
    return w;
}
static void set_title(struct win *w, const char *s) { g_free(w->title); w->title = g_strdup(s); gtk_window_set_title(GTK_WINDOW(w->window), s); }

bool is_shown(uint32_t id) { return g_hash_table_contains(wins, GUINT_TO_POINTER(id)); }
void show_window(uint32_t id) { expecting = now_ms(); send_id('A', id); }
void open_app(struct computer *c, char type, const char *app) {
    expecting = now_ms();
    if (c->up) { link_send(c->link, type, app, strlen(app)); return; }
    g_ptr_array_add(c->wanted, g_strdup_printf("%c%s", type, app));
    if (c->taken) { c->taken = false; link_start(c->link); }
}

// Nothing to show and nothing asked for: gone until it is opened again, which takes no time.
static gboolean quit_now(void *u) {
    (void)u;
    if (!g_hash_table_size(wins) && !launcher_visible() && now_ms() - expecting > 20000 && !debug) {
        for (guint i = 0; i < computers->len; i++) link_stop(((struct computer *)computers->pdata[i])->link);
        g_application_quit(G_APPLICATION(gtk));
    }
    return G_SOURCE_REMOVE;
}
void maybe_quit(void) { g_timeout_add(MAX(500, 20500 - (now_ms() - expecting)), quit_now, NULL); g_timeout_add(500, quit_now, NULL); }

// ---------- what servers say ----------

void linked(struct computer *c, bool up) {
    GHashTableIter it;
    void *v;
    fprintf(stderr, "anywin: %s %s\n", c->name, up ? "connected" : "lost");
    if (up) {
        uint8_t half = decoder_wants_half();
        g_hash_table_remove_all(c->seen);
        g_hash_table_remove_all(c->known);
        g_hash_table_remove(has_clip, c);
        link_send(c->link, 'V', &half, 1);
        if (launcher_visible() || !c->apps->len) computer_ask_apps(c);
        for (guint i = 0; i < c->wanted->len; i++) { const char *s = c->wanted->pdata[i]; open_app(c, s[0], s + 1); }
        g_ptr_array_set_size(c->wanted, 0);
    }
    if (focused && focused->c == c) g_hash_table_remove_all(keys);
    g_hash_table_iter_init(&it, wins);
    while (g_hash_table_iter_next(&it, NULL, &v)) {
        struct win *w = v;
        if (w->c != c) continue;
        g_ptr_array_set_size(w->popups, 0);
        if (!up) { w->dimmed = true; note(w, c->taken ? " In use in another AnyWin " : " Reconnecting… "); }
        gtk_widget_queue_draw(w->view);
    }
    launcher_changed();
}

struct shape { GdkTexture *t; int hx, hy; double k; };
static GdkTexture *cursor_texture(GdkCursor *c, int size, double scale, int *w, int *h, int *hx, int *hy, void *u) {
    (void)c; (void)size; (void)scale;
    struct shape *s = u;
    *w = lround(gdk_texture_get_width(s->t) / s->k); *h = lround(gdk_texture_get_height(s->t) / s->k);
    *hx = s->hx; *hy = s->hy;
    return g_object_ref(s->t);
}
static void shape_free(void *u) { g_object_unref(((struct shape *)u)->t); g_free(u); }
static void set_cursor(struct rd *r) {
    int kind = r8(r);
    GdkCursor *n = NULL;
    if (kind == 0) n = gdk_cursor_new_from_name("none", NULL);
    else if (kind == 1) { char *s = rstr(r); n = gdk_cursor_new_from_name(s, NULL); if (!n) n = gdk_cursor_new_from_name("default", NULL); g_free(s); }
    else {
        struct picture p = {0};
        p.pw = r16(r); p.ph = r16(r);
        int hx = r16(r), hy = r16(r), k = r16(r);
        p.d = (uint8_t *)r->p; p.n = r->n;
        if (!k || p.pw > 512 || p.ph > 512) return;
        GdkTexture *t = popup_texture(&p);
        if (!t) return;
        struct shape *s = g_new0(struct shape, 1);
        *s = (struct shape){t, hx, hy, k / 120.0};
        n = gdk_cursor_new_from_callback(cursor_texture, s, shape_free, NULL);
    }
    if (!n) return;
    g_clear_object(&cursor);
    cursor = n;
    GHashTableIter it;
    void *v;
    g_hash_table_iter_init(&it, wins);
    while (g_hash_table_iter_next(&it, NULL, &v)) gtk_widget_set_cursor(((struct win *)v)->view, cursor);
}

static void on_window(struct computer *c, struct rd *r) {
    uint32_t id = r32(r), parent = r32(r);
    int flags = r8(r), width = r16(r), height = r16(r);
    r16(r); r16(r);
    char *cls = rstr(r), *title = rstr(r), *app = rstr(r);
    id = c->index << 24 | (id & 0xffffff);
    if (parent) parent = c->index << 24 | (parent & 0xffffff);
    const char *name = *title ? title : cls, *what = *app ? app : cls;
    g_hash_table_add(c->seen, GUINT_TO_POINTER(id));
    if (!(flags & 1)) {
        struct info *i = g_new0(struct info, 1);
        *i = (struct info){id, g_strdup(what), g_strdup(name), flags & 4};
        g_hash_table_insert(c->known, GUINT_TO_POINTER(id), i);
    }
    struct win *w = g_hash_table_lookup(wins, GUINT_TO_POINTER(id));
    if (flags & 2) { if (w) close_window(id); }
    else {
        bool fresh = !w;
        if (fresh) w = new_window(c, id, parent, flags & 1, width, height, what);
        set_title(w, name);
        if (fresh) { gtk_window_present(GTK_WINDOW(w->window)); if (locked) note(w, " Keyboard locked "); }
        if (fresh || w->dimmed) {
            w->dimmed = false;
            if (!fresh) note(w, locked ? " Keyboard locked " : "");
            tell_size(w, true);
            check_visible(w, true);
            if (focused == w) { send_id('f', id); share_clipboard(); }
            gtk_widget_queue_draw(w->view);
        }
    }
    g_free(cls); g_free(title); g_free(app);
    launcher_changed();
}

void message(struct computer *c, uint8_t type, const uint8_t *d, size_t n) {
    struct rd r = {d, n};
    #define ID(x) (c->index << 24 | ((x) & 0xffffff))
    struct win *w;
    switch (type) {
    case 'I': { char *os = rstr(&r), *name = rstr(&r); computer_named(c, os, name); g_free(os); g_free(name); launcher_changed(); break; }
    case 'A': computer_got_apps(c, d, n); break;
    case 'E': { char *s = g_utf8_make_valid((const char *)d, n); launcher_say(s); g_free(s); break; }
    case 'W': on_window(c, &r); break;
    case 'P': {
        uint32_t id = ID(r32(&r)), parent = ID(r32(&r));
        int x = r32(&r), y = r32(&r), pw = r16(&r), ph = r16(&r);
        w = g_hash_table_lookup(wins, GUINT_TO_POINTER(parent));
        if (!w) break;
        struct popup *p = NULL;
        for (guint i = 0; i < w->popups->len; i++) if (((struct popup *)w->popups->pdata[i])->id == id) p = w->popups->pdata[i];
        if (!p) { p = g_new0(struct popup, 1); p->id = id; g_ptr_array_add(w->popups, p); }
        p->x = x; p->y = y; p->w = pw; p->h = ph;
        gtk_widget_queue_draw(w->view);
        break;
    }
    case 'D': {
        uint32_t id = ID(r32(&r));
        GHashTableIter it;
        void *v;
        g_hash_table_iter_init(&it, wins);
        while (g_hash_table_iter_next(&it, NULL, &v)) for (guint i = 0; i < ((struct win *)v)->popups->len; i++)
            if (((struct popup *)((struct win *)v)->popups->pdata[i])->id == id) { g_ptr_array_remove_index(((struct win *)v)->popups, i--); gtk_widget_queue_draw(((struct win *)v)->view); }
        g_hash_table_remove(c->known, GUINT_TO_POINTER(id));
        close_window(id);
        launcher_changed();
        break;
    }
    case 'S': {
        GList *l = g_hash_table_get_values(wins);
        for (GList *i = l; i; i = i->next) { w = i->data; if (w->c == c && !g_hash_table_contains(c->seen, GUINT_TO_POINTER(w->id))) close_window(w->id); }
        g_list_free(l);
        launcher_changed();
        break;
    }
    case 'F': if ((w = g_hash_table_lookup(wins, GUINT_TO_POINTER(ID(r32(&r))))) && (focused || now_ms() - expecting < 20000)) gtk_window_present(GTK_WINDOW(w->window)); break;
    case 'M':
        if ((w = g_hash_table_lookup(wins, GUINT_TO_POINTER(ID(r32(&r))))) && w->buttons) {
            GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(w->window));
            GdkSeat *seat = gdk_display_get_default_seat(gdk_display_get_default());
            w->buttons = 0;
            gdk_toplevel_begin_move(GDK_TOPLEVEL(s), gdk_seat_get_pointer(seat), 1, w->px, w->py, GDK_CURRENT_TIME);
        }
        break;
    case 'C': set_cursor(&r); break;
    case 'T': {
        char *s = g_utf8_make_valid((const char *)d, n);
        if (debug) { printf("clipboard %s\n", s); fflush(stdout); g_free(s); break; }
        gdk_clipboard_set_text(gdk_display_get_clipboard(gdk_display_get_default()), s);
        g_hash_table_remove_all(has_clip);
        g_hash_table_add(has_clip, c);
        g_free(s);
        break;
    }
    }
}

// ---------- start ----------

// Names from ~/.ssh/config, or pairing codes. A code can be for several computers.
void add_computers(const char *text) {
    char **l = g_strsplit_set(text, " \n\t,", -1);
    for (int i = 0; l[i]; i++) {
        if (!*l[i] || *l[i] == '-') continue;
        GPtrArray *specs = g_ptr_array_new_with_free_func(g_free);
        if (g_str_has_prefix(l[i], "anywin://pair/")) {
            char **f = g_strsplit(l[i] + 14, "/", -1);
            guint n = g_strv_length(f);
            char mine[64] = ""; int p; uint64_t t;
            computer_here(mine, &p, &t);           // a code can be for several computers, and one of them can be this one
            for (guint k = 0; k + 2 < n; k += 3) if (strcmp(f[k], mine)) g_ptr_array_add(specs, g_strdup_printf("anywin://pair/%s/%s/%s", f[k], f[k + 1], f[k + 2]));
            g_strfreev(f);
        } else g_ptr_array_add(specs, g_strdup(l[i]));
        for (guint k = 0; k < specs->len; k++) {
            bool have = false;
            for (guint m = 0; m < computers->len; m++) have |= !strcmp(((struct computer *)computers->pdata[m])->spec, specs->pdata[k]);
            if (!have) computer_add(specs->pdata[k], device);
        }
        g_ptr_array_free(specs, TRUE);
    }
    g_strfreev(l);
    computers_save();
    launcher_changed();
}

static gboolean on_stdin(int fd, GIOCondition cond, void *u);
static void startup(GApplication *a, void *u) {
    (void)a; (void)u;
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_string(css,
        ".badge { background: rgba(0,0,0,.7); color: white; font: 11px monospace; padding: 3px 6px; margin: 8px; }"
        ".launcher entry { font-size: 19px; border: none; box-shadow: none; outline: none; background: none; min-height: 40px; }"
        ".launcher list { background: none; } .launcher row { padding: 5px 10px; border-radius: 8px; margin: 1px 8px; min-height: 26px; }"
        ".launcher .head { font-size: 11px; font-weight: bold; opacity: .6; padding: 6px 10px 0; min-height: 0; } .launcher .note { font-size: 12px; opacity: .6; } .launcher .foot { font-size: 11px; opacity: .7; }");
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_application_hold(G_APPLICATION(gtk));
    g_signal_connect(gdk_display_get_clipboard(gdk_display_get_default()), "changed", G_CALLBACK(on_clipboard), NULL);
    pictures = g_async_queue_new();
    g_thread_new("pictures", decode_all, NULL);
    char *f = config_path("device"), *s = NULL;
    if (!g_getenv("ANYWIN_SERVER") && g_file_get_contents(f, &s, NULL, NULL)) device = g_ascii_strtoull(s, NULL, 16);
    if (!device) {
        (void)!getrandom(&device, sizeof device, 0);
        g_free(s);
        s = g_strdup_printf("%016" G_GINT64_MODIFIER "x\n", device);
        if (!g_getenv("ANYWIN_SERVER")) g_file_set_contents(f, s, -1, NULL);
    }
    g_free(s); g_free(f);
    char **l = g_getenv("ANYWIN_SERVER") ? g_strsplit(g_getenv("ANYWIN_SERVER"), " ", -1) : computers_saved();
    for (int i = 0; l[i]; i++) if (*l[i]) computer_add(l[i], device);
    g_strfreev(l);
    if (debug) g_unix_fd_add(0, G_IO_IN | G_IO_HUP, on_stdin, NULL);
}
static void activate(GApplication *a, void *u) { (void)a; (void)u; launcher_show(); }

// Commands for tests, on stdin.
static gboolean on_stdin(int fd, GIOCondition cond, void *u) {
    (void)cond; (void)u;
    static GString *in;
    char b[512], *e;
    ssize_t n = read(fd, b, sizeof b);
    if (n <= 0) { g_application_quit(G_APPLICATION(gtk)); return G_SOURCE_REMOVE; }
    if (!in) in = g_string_new(NULL);
    g_string_append_len(in, b, n);
    while ((e = strchr(in->str, '\n'))) {
        *e = 0;
        char **a = g_strsplit(in->str, " ", 4);
        struct computer *c = computers->len ? computers->pdata[0] : NULL;
        guint k = g_strv_length(a);
        uint32_t id = k > 1 ? strtoul(a[1], NULL, 10) : 0;
        struct win *w = g_hash_table_lookup(wins, GUINT_TO_POINTER(id));
        if (!strcmp(a[0], "open") && k > 1) open_app(c, 'O', a[1]);
        else if (!strcmp(a[0], "new") && k > 1) open_app(c, 'N', a[1]);
        else if (!strcmp(a[0], "show")) show_window(id);
        else if (!strcmp(a[0], "close") && w) gtk_window_close(GTK_WINDOW(w->window));
        else if (!strcmp(a[0], "quit") && w) { GByteArray *x = about(id); put8(x, 1); send_to(id, 'X', x); }
        else if (!strcmp(a[0], "focus") && w) set_focus(w);
        else if (!strcmp(a[0], "key") && k > 1) { a_key(id, k > 2 ? strtoul(a[2], NULL, 16) : 0, true); a_key(id, 0, false); }
        else if (!strcmp(a[0], "launcher")) launcher_show();
        else if (!strcmp(a[0], "dump")) { char *s = launcher_dump(); fputs(s, stdout); g_free(s); }
        else if (!strcmp(a[0], "press") && k > 1) launcher_key(in->str + 6);
        else if (!strcmp(a[0], "list")) {
            GHashTableIter it;
            void *v;
            g_hash_table_iter_init(&it, wins);
            while (g_hash_table_iter_next(&it, NULL, &v)) {
                w = v;
                printf("window %u %s '%s' view=%dx%d picture=%dx%d in %dx%d %s popups=%u active=%d dimmed=%d\n", w->id, w->app, w->title, gtk_widget_get_width(w->view), gtk_widget_get_height(w->view),
                       w->w, w->h, w->pw, w->ph, w->tex ? G_OBJECT_TYPE_NAME(w->tex) : "-", w->popups->len, focused == w, w->dimmed);
            }
            for (guint i = 0; i < computers->len; i++) { c = computers->pdata[i]; printf("computer %s mac=%d up=%d apps=%u known=%u rtt=%d\n", c->name, c->mac, c->up, c->apps->len, g_hash_table_size(c->known), link_rtt(c->link)); }
            printf("frames=%u locked=%d\n", frames, locked);
        }
        fflush(stdout);
        g_strfreev(a);
        g_string_erase(in, 0, e - in->str + 1);
    }
    return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv) {
    computers = g_ptr_array_new();
    wins = g_hash_table_new(NULL, NULL);
    keys = g_hash_table_new(NULL, NULL);
    has_clip = g_hash_table_new(NULL, NULL);
    debug = g_getenv("ANYWIN_DEBUG");
    // for install.sh: is there what it needs to show windows, or to send them?
    if (argc > 1 && !strcmp(argv[1], "--check")) return !avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (argc > 1 && !strcmp(argv[1], "--check-server")) return !avcodec_find_encoder_by_name("hevc_nvenc");
    if (argc > 2 && !strcmp(argv[1], "--add")) {            // for install-linux.sh
        char *f = config_path("computers"), *s = NULL;
        g_file_get_contents(f, &s, NULL, NULL);
        GString *o = g_string_new(s ? s : "");
        char **l = g_strsplit(o->str, "\n", -1);
        for (int i = 2; i < argc; i++) if (!g_strv_contains((const char *const *)l, argv[i])) g_string_append_printf(o, "%s\n", argv[i]);
        return !g_file_set_contents_full(f, o->str, o->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
    }
    g_set_prgname("anywin");
    gtk = gtk_application_new("local.anywin.viewer", debug ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(gtk, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(gtk, "activate", G_CALLBACK(activate), NULL);
    return g_application_run(G_APPLICATION(gtk), 1, argv);
}
