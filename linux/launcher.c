// The way in: everything that is open and installed on the servers. Type, press Return. The same as on the Mac.
#include "app.h"
#include <qrencode.h>
#include <string.h>

struct row { enum { HEAD, WINDOW, APP, ALL, NEW, PHONE, ADD } kind; struct computer *c; uint32_t id; char *app, *title, *note; int score; };

static GtkWidget *win, *entry, *chips, *more, *list, *scroll, *foot, *empty;
static GPtrArray *rows;
static uint32_t filter;             // a computer's index; 0 is all of them
static struct computer *choosing;
static char *choosing_app, *said;
static guint due;
static bool filling;

static void row_free(void *p) { struct row *r = p; g_free(r->app); g_free(r->title); g_free(r->note); g_free(r); }
static struct row *add(int kind, struct computer *c, uint32_t id, const char *app, const char *title, int score) {
    struct row *r = g_new0(struct row, 1);
    r->kind = kind; r->c = c; r->id = id; r->app = g_strdup(app); r->title = g_strdup(title); r->score = score;
    return r;
}
static char *folded(const char *s) {
    char *n = g_utf8_normalize(s, -1, G_NORMALIZE_ALL);
    GString *o = g_string_new(NULL);
    for (const char *p = n ? n : ""; *p; p = g_utf8_next_char(p)) { gunichar u = g_utf8_get_char(p); if (!g_unichar_ismark(u)) g_string_append_unichar(o, g_unichar_tolower(u)); }
    g_free(n);
    return g_string_free(o, FALSE);
}
// How well it fits what was typed; -1 if it doesn't.
static int score(const char *name, const char *more, const char *also) {
    char *q = folded(gtk_editable_get_text(GTK_EDITABLE(entry))), *n = folded(name), *m = folded(more), *a = folded(also);
    char **w = g_strsplit(q, " ", -1), *first = NULL;
    int s = 0;
    for (int i = 0; w[i]; i++) {
        if (!*w[i]) continue;
        if (!first) first = w[i];
        if (!strstr(n, w[i]) && !strstr(m, w[i]) && !strstr(a, w[i])) s = -1;
    }
    if (first && s == 0) {
        char *sp = g_strconcat(" ", first, NULL);
        s = g_str_has_prefix(n, first) ? 0 : strstr(n, sp) ? 1 : strstr(n, first) ? 2 : 3;
        g_free(sp);
    }
    g_strfreev(w); g_free(q); g_free(n); g_free(m); g_free(a);
    return s;
}
static gint by_score(gconstpointer a, gconstpointer b) {
    const struct row *x = *(struct row *const *)a, *y = *(struct row *const *)b;
    if (x->score != y->score) return x->score - y->score;
    return x->kind == APP ? g_utf8_collate(x->title, y->title) : x->id < y->id ? -1 : x->id > y->id;
}
static int selected(void) { GtkListBoxRow *r = gtk_list_box_get_selected_row(GTK_LIST_BOX(list)); return r ? gtk_list_box_row_get_index(r) : -1; }
static void go_to(int i) {
    GtkListBoxRow *r = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), i);
    if (!r) return;
    gtk_list_box_select_row(GTK_LIST_BOX(list), r);
    GtkAdjustment *a = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
    graphene_rect_t b;
    if (i <= 1) gtk_adjustment_set_value(a, 0);
    else if (gtk_widget_compute_bounds(GTK_WIDGET(r), list, &b)) gtk_adjustment_clamp_page(a, b.origin.y, b.origin.y + b.size.height);
}
static void first(void) { for (guint i = 0; i < rows->len; i++) if (((struct row *)rows->pdata[i])->kind != HEAD) { go_to(i); return; } gtk_list_box_unselect_all(GTK_LIST_BOX(list)); }
static void move(int d) {
    int i = selected();
    do i += d; while (i >= 0 && i < (int)rows->len && ((struct row *)rows->pdata[i])->kind == HEAD);
    if (i >= 0 && i < (int)rows->len) go_to(i);
}

static GtkWidget *row_widget(struct row *r) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10), *t = gtk_label_new(r->title);
    if (r->kind == HEAD) { gtk_widget_add_css_class(t, "head"); gtk_box_append(GTK_BOX(box), t); return box; }
    GtkWidget *i = gtk_image_new_from_icon_name(r->kind == NEW || r->kind == ADD ? "list-add-symbolic" : r->kind == PHONE ? "phone-symbolic" : r->app && !strcmp(r->app, SCREEN_APP) ? "video-display-symbolic" : "focus-windows-symbolic");
    struct app *a = r->app && r->kind <= APP ? (struct app *)computer_app(r->c, r->app) : NULL;
    if (a && !a->tex && a->icon) { a->tex = gdk_texture_new_from_filename(a->icon, NULL); if (!a->tex) g_clear_pointer(&a->icon, g_free); }
    if (a && a->tex) gtk_image_set_from_paintable(GTK_IMAGE(i), GDK_PAINTABLE(a->tex));
    gtk_image_set_pixel_size(GTK_IMAGE(i), 24);
    gtk_label_set_ellipsize(GTK_LABEL(t), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(t), 0);
    gtk_widget_set_hexpand(t, TRUE);
    gtk_box_append(GTK_BOX(box), i);
    gtk_box_append(GTK_BOX(box), t);
    if (r->note && *r->note) { GtkWidget *n = gtk_label_new(r->note); gtk_widget_add_css_class(n, "note"); gtk_box_append(GTK_BOX(box), n); }
    return box;
}
static void on_chip(GtkToggleButton *b, void *u);
static void take_all(GPtrArray *to, const char *head, GPtrArray *from) {
    if (from->len) g_ptr_array_add(to, add(HEAD, NULL, 0, NULL, head, 0));
    for (guint i = 0; i < from->len; i++) g_ptr_array_add(to, from->pdata[i]);
    g_ptr_array_free(from, TRUE);
}
static char *key_of(struct row *r) { return r ? g_strdup_printf("%d/%u/%u/%s", r->kind, r->c ? r->c->index : 0, r->id, r->app ? r->app : "") : g_strdup(""); }

static void fill(void) {
    if (!win) return;
    bool there = !filter;
    for (guint i = 0; i < computers->len; i++) there |= ((struct computer *)computers->pdata[i])->index == filter;
    if (!there) filter = 0;
    filling = true;
    GtkWidget *w;
    while ((w = gtk_widget_get_first_child(chips))) gtk_box_remove(GTK_BOX(chips), w);
    for (guint i = 0; computers->len > 1 && i <= computers->len; i++) {
        struct computer *c = i ? computers->pdata[i - 1] : NULL;
        w = gtk_toggle_button_new_with_label(c ? c->name : "All");
        gtk_widget_set_focusable(w, FALSE);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), filter == (c ? c->index : 0));
        g_signal_connect(w, "toggled", G_CALLBACK(on_chip), GUINT_TO_POINTER(c ? c->index : 0));
        gtk_box_append(GTK_BOX(chips), w);
    }
    int at = selected();
    bool only_setup = true;            // the first app takes over from what was only there for want of one
    for (guint i = 0; i < rows->len; i++) { int k = ((struct row *)rows->pdata[i])->kind; only_setup &= k == HEAD || k >= PHONE; }
    char *was = key_of(at >= 0 && at < (int)rows->len ? rows->pdata[at] : NULL);
    g_ptr_array_set_size(rows, 0);
    if (choosing && !g_ptr_array_find(computers, choosing, NULL)) choosing = NULL;
    bool several = computers->len > 1 && !filter, typed = *gtk_editable_get_text(GTK_EDITABLE(entry));
    GString *away = g_string_new(NULL);
    if (choosing) {
        const struct app *a = computer_app(choosing, choosing_app);
        char *ask = g_strdup_printf("Which %s window?", a ? a->name : choosing_app);
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), ask);
        g_free(ask);
        if (!typed) g_ptr_array_add(rows, add(ALL, choosing, 0, choosing_app, "All Windows", 0));
        GPtrArray *l = computer_windows(choosing, choosing_app);
        for (guint i = 0; i < l->len; i++) {
            struct info *n = l->pdata[i];
            if (score(n->title, "", "") < 0) continue;
            struct row *r = add(WINDOW, choosing, n->id, n->app, n->title, 0);
            r->note = g_strdup(is_shown(n->id) ? "here" : n->away ? "on another device" : "");
            g_ptr_array_add(rows, r);
        }
        g_ptr_array_free(l, TRUE);
        if (!typed) g_ptr_array_add(rows, add(NEW, choosing, 0, choosing_app, "New Window", 0));
        gtk_label_set_text(GTK_LABEL(foot), "↩ Open    Esc Back");
    } else {
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Open an app or window…");
        GPtrArray *open = g_ptr_array_new(), *apps = g_ptr_array_new();
        for (guint i = 0; i < computers->len; i++) {
            struct computer *c = computers->pdata[i];
            if (filter && c->index != filter) continue;
            if (!c->up) g_string_append_printf(away, "%s%s", away->len ? ", " : "", c->name);
            GPtrArray *l = computer_windows(c, NULL);
            for (guint k = 0; k < l->len; k++) {
                struct info *n = l->pdata[k];
                const struct app *a = computer_app(c, n->app);
                int s = strcmp(n->app, SCREEN_APP) ? score(n->title, a ? a->name : n->app, c->name) : -1;
                if (s < 0) continue;
                struct row *r = add(WINDOW, c, n->id, n->app, n->title, s);
                const char *state = is_shown(n->id) ? "here" : n->away ? "on another device" : "";
                r->note = g_strconcat(state, *state && several ? "  ·  " : "", several ? c->name : "", NULL);
                g_ptr_array_add(open, r);
            }
            g_ptr_array_free(l, TRUE);
            for (guint k = 0; k < c->apps->len; k++) {
                struct app *a = c->apps->pdata[k];
                int s = score(a->name, a->words, c->name);
                if (s < 0) continue;
                struct row *r = add(APP, c, 0, a->id, a->name, s);
                GPtrArray *of = computer_windows(c, a->id);
                char *n = of->len > 1 ? g_strdup_printf("%u windows", of->len) : g_strdup("");
                r->note = g_strconcat(n, *n && several ? "  ·  " : "", several ? c->name : "", NULL);
                g_free(n);
                g_ptr_array_free(of, TRUE);
                g_ptr_array_add(apps, r);
            }
        }
        g_ptr_array_sort(open, by_score);
        g_ptr_array_sort(apps, by_score);
        // Looking for an app by its name is the usual thing; its windows come with it.
        bool apps_first = typed && apps->len && (!open->len || ((struct row *)apps->pdata[0])->score <= ((struct row *)open->pdata[0])->score);
        if (apps_first) take_all(rows, "Apps", apps);
        take_all(rows, "Open Windows", open);
        if (!apps_first) take_all(rows, "Apps", apps);
        // In the list too, so that it's found by looking or typing.
        GPtrArray *set = g_ptr_array_new();
        if (score("Add a Computer…", "connect server pair mac linux", "") >= 0) g_ptr_array_add(set, add(ADD, NULL, 0, NULL, "Add a Computer…", 0));
        if (score("Connect a Phone…", "android device pair qr code scan", "") >= 0) g_ptr_array_add(set, add(PHONE, NULL, 0, NULL, "Connect a Phone…", 0));
        take_all(rows, "Set Up", set);
        gtk_label_set_text(GTK_LABEL(foot), computers->len > 1 ? "↩ Open    Ctrl ↩ All Windows    Ctrl N New Window    Tab Next Computer" : "↩ Open    Ctrl ↩ All Windows    Ctrl N New Window");
    }
    if (said) gtk_label_set_text(GTK_LABEL(foot), said);
    else if (away->len) { char *s = g_strdup_printf("Connecting to %s…", away->str); gtk_label_set_text(GTK_LABEL(foot), s); g_free(s); }
    else if (!computers->len) gtk_label_set_text(GTK_LABEL(foot), "No computers yet. Add one to open its apps here.");
    g_string_free(away, TRUE);

    gtk_list_box_remove_all(GTK_LIST_BOX(list));
    int same = -1;
    for (guint i = 0; i < rows->len; i++) {
        struct row *r = rows->pdata[i];
        GtkWidget *l = gtk_list_box_row_new();
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(l), row_widget(r));
        gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(l), r->kind != HEAD);
        gtk_widget_set_focusable(l, FALSE);
        gtk_list_box_append(GTK_LIST_BOX(list), l);
        char *k = key_of(r);
        if (r->kind != HEAD && !strcmp(k, was) && !(only_setup && r->kind >= PHONE)) same = i;
        g_free(k);
    }
    g_free(was);
    gtk_label_set_text(GTK_LABEL(empty), "Nothing by that name");
    gtk_widget_set_visible(empty, !rows->len);
    if (same >= 0) gtk_list_box_select_row(GTK_LIST_BOX(list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), same)); else first();
    filling = false;
}
static gboolean fill_now(void *u) { (void)u; due = 0; fill(); return G_SOURCE_REMOVE; }
void launcher_changed(void) { if (!due && launcher_visible()) due = g_timeout_add(50, fill_now, NULL); }
bool launcher_visible(void) { return win && gtk_widget_get_visible(win); }

static void hide(void) {
    if (!launcher_visible()) return;
    gtk_widget_set_visible(win, FALSE);
    maybe_quit();
}
static void connect_phone(void);
static void clear(void) { gtk_editable_set_text(GTK_EDITABLE(entry), ""); fill(); first(); }
static void go(char how) {          // 'O' all windows, 'N' a new one, 0 what the row says
    int i = selected();
    if (i < 0 || i >= (int)rows->len) return;
    struct row *r = rows->pdata[i];
    struct computer *c = r->c;
    if (r->kind == PHONE) { connect_phone(); return; }
    if (r->kind == ADD) { gtk_menu_button_popup(GTK_MENU_BUTTON(more)); return; }
    if (r->kind == WINDOW && !how) show_window(r->id);
    else if (r->kind == APP && !how && c->up) {
        GPtrArray *l = computer_windows(c, r->app);
        guint n = l->len;
        g_ptr_array_free(l, TRUE);
        if (n > 1) { choosing = c; g_free(choosing_app); choosing_app = g_strdup(r->app); clear(); return; }
        open_app(c, 'O', r->app);
    } else open_app(c, how ? how : r->kind == NEW ? 'N' : 'O', r->app);
    hide();
}
static void pick(uint32_t f) { filter = f; choosing = NULL; fill(); first(); gtk_widget_grab_focus(entry); }
static gboolean pick_later(void *u) { pick(GPOINTER_TO_UINT(u)); return G_SOURCE_REMOVE; }
static void on_chip(GtkToggleButton *b, void *u) { (void)b; if (!filling) g_idle_add(pick_later, u); }
static void step(int d) {
    if (computers->len < 2) return;
    int at = 0, n = computers->len + 1;
    for (guint i = 0; i < computers->len; i++) if (((struct computer *)computers->pdata[i])->index == filter) at = i + 1;
    at = (at + d + n) % n;
    pick(at ? ((struct computer *)computers->pdata[at - 1])->index : 0);
}
static void on_type(GtkEditable *e, void *u) { (void)e; (void)u; g_clear_pointer(&said, g_free); fill(); first(); }
static void on_row(GtkListBox *l, GtkListBoxRow *r, void *u) { (void)l; (void)u; gtk_list_box_select_row(GTK_LIST_BOX(list), r); go(0); }

static gboolean on_key(GtkEventControllerKey *k, guint v, guint code, GdkModifierType st, void *u) {
    (void)k; (void)code; (void)u;
    bool ctrl = st & GDK_CONTROL_MASK;
    if (ctrl && v >= GDK_KEY_1 && v <= GDK_KEY_9) {
        guint n = v - GDK_KEY_1;
        if (n <= computers->len) pick(n ? ((struct computer *)computers->pdata[n - 1])->index : 0);
        return TRUE;
    }
    switch (v) {
    case GDK_KEY_Up: move(-1); return TRUE;
    case GDK_KEY_Down: move(1); return TRUE;
    case GDK_KEY_Page_Up: for (int i = 0; i < 8; i++) move(-1); return TRUE;
    case GDK_KEY_Page_Down: for (int i = 0; i < 8; i++) move(1); return TRUE;
    case GDK_KEY_Tab: step(1); return TRUE;
    case GDK_KEY_ISO_Left_Tab: step(-1); return TRUE;
    case GDK_KEY_Return: case GDK_KEY_KP_Enter: go(ctrl ? 'O' : 0); return TRUE;
    case GDK_KEY_n: if (ctrl) { go('N'); return TRUE; } break;
    case GDK_KEY_Escape:
        if (choosing) { choosing = NULL; clear(); } else if (*gtk_editable_get_text(GTK_EDITABLE(entry))) clear(); else hide();
        return TRUE;
    }
    return FALSE;
}

// ---------- computers ----------

static void on_add(GtkWidget *w, void *u) {
    (void)w;
    add_computers(gtk_editable_get_text(GTK_EDITABLE(u)));
    gtk_editable_set_text(GTK_EDITABLE(u), "");
    fill();
}
static void on_remove(GtkButton *b, void *u) { gtk_popover_popdown(GTK_POPOVER(gtk_widget_get_ancestor(GTK_WIDGET(b), GTK_TYPE_POPOVER))); if (g_ptr_array_find(computers, u, NULL)) computer_remove(u); }
static void on_menu(GtkWidget *pop, void *u) {
    (void)u;
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    for (guint i = 0; i < computers->len; i++) {
        struct computer *c = computers->pdata[i];
        char *s = c->up ? g_strdup_printf("%s: connected (%d ms)", c->name, link_rtt(c->link)) : g_strdup_printf("%s: %s", c->name, c->taken ? "in use in another AnyWin" : "connecting…");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *l = gtk_label_new(s), *b = gtk_button_new_with_label("Remove");
        g_free(s);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_widget_set_hexpand(l, TRUE);
        g_signal_connect(b, "clicked", G_CALLBACK(on_remove), c);
        gtk_box_append(GTK_BOX(line), l); gtk_box_append(GTK_BOX(line), b);
        gtk_box_append(GTK_BOX(box), line);
    }
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), *e = gtk_entry_new(), *b = gtk_button_new_with_label("Add");
    gtk_entry_set_placeholder_text(GTK_ENTRY(e), "Code or SSH name");
    gtk_editable_set_width_chars(GTK_EDITABLE(e), 32);
    g_signal_connect(e, "activate", G_CALLBACK(on_add), e);
    g_signal_connect(b, "clicked", G_CALLBACK(on_add), e);
    gtk_box_append(GTK_BOX(line), e); gtk_box_append(GTK_BOX(line), b);
    gtk_box_append(GTK_BOX(box), line);
    GtkWidget *how = gtk_label_new("Install AnyWin on it first. Its code is what anywin-pair prints on Linux,\nor Connect a Phone, Copy Code on a Mac. Its SSH name works too.");
    gtk_label_set_xalign(GTK_LABEL(how), 0);
    gtk_widget_add_css_class(how, "note");
    gtk_box_append(GTK_BOX(box), how);
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_grab_focus(e);
}

// ---------- phone ----------

#define PHONE_APP "https://github.com/alanfortlink/anywin/releases/latest/download/AnyWin.apk"
static GtkWidget *qr(const char *text, const char *title, const char *about) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8), *t = gtk_label_new(title), *n = gtk_label_new(about);
    QRcode *q = QRcode_encodeString8bit(text, 0, QR_ECLEVEL_M);
    gtk_widget_add_css_class(t, "heading");
    gtk_label_set_xalign(GTK_LABEL(t), 0);
    gtk_label_set_xalign(GTK_LABEL(n), 0);
    gtk_label_set_wrap(GTK_LABEL(n), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(n), 30);
    gtk_widget_add_css_class(n, "note");
    gtk_box_append(GTK_BOX(box), t);
    if (q) {
        int k = 6, w = (q->width + 8) * k;            // with the white edge a reader needs
        guint8 *p = g_malloc(w * w);
        memset(p, 255, w * w);
        for (int y = 0; y < q->width * k; y++) for (int x = 0; x < q->width * k; x++) if (q->data[y / k * q->width + x / k] & 1) p[(y + 4 * k) * w + x + 4 * k] = 0;
        GBytes *b = g_bytes_new_take(p, w * w);
        GdkTexture *x = gdk_memory_texture_new(w, w, GDK_MEMORY_G8, b, w);
        GtkWidget *i = gtk_picture_new_for_paintable(GDK_PAINTABLE(x));
        gtk_widget_set_size_request(i, 250, 250);
        gtk_box_append(GTK_BOX(box), i);
        g_object_unref(x);
        g_bytes_unref(b);
        QRcode_free(q);
    }
    gtk_box_append(GTK_BOX(box), n);
    return box;
}
static void copy_code(GtkButton *b, void *u) { (void)b; gdk_clipboard_set_text(gdk_display_get_clipboard(gdk_display_get_default()), u); }
static void got_code(GObject *o, GAsyncResult *res, void *u) {
    (void)o; (void)u;
    char *code = g_task_propagate_pointer(G_TASK(res), NULL);
    if (!code) { launcher_say("Can't reach any computer. Is Tailscale on?"); return; }
    launcher_show();
    g_clear_pointer(&said, g_free);
    GtkWidget *w = gtk_window_new(), *all = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16), *two = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 28), *b = gtk_button_new_with_label("Copy Code");
    GtkWidget *n = gtk_label_new("Anyone with the second code and access to your tailnet can use these computers, so don't share it.");
    gtk_window_set_title(GTK_WINDOW(w), "Connect a Phone");
    gtk_window_set_transient_for(GTK_WINDOW(w), GTK_WINDOW(win));
    gtk_window_set_resizable(GTK_WINDOW(w), FALSE);
    gtk_widget_set_margin_start(all, 24); gtk_widget_set_margin_end(all, 24); gtk_widget_set_margin_top(all, 20); gtk_widget_set_margin_bottom(all, 20);
    gtk_box_append(GTK_BOX(two), qr(PHONE_APP, "1. Get the App", "Scan with the phone's camera to download AnyWin for Android. The phone needs Tailscale too."));
    gtk_box_append(GTK_BOX(two), qr(code, "2. Connect", "Scan in AnyWin on the phone, once. It connects all the computers in this list."));
    gtk_label_set_wrap(GTK_LABEL(n), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(n), 60);
    gtk_label_set_xalign(GTK_LABEL(n), 0);
    gtk_widget_set_halign(b, GTK_ALIGN_START);
    g_signal_connect_data(b, "clicked", G_CALLBACK(copy_code), code, (GClosureNotify)(void *)g_free, 0);
    gtk_box_append(GTK_BOX(all), two); gtk_box_append(GTK_BOX(all), n); gtk_box_append(GTK_BOX(all), b);
    gtk_window_set_child(GTK_WINDOW(w), all);
    gtk_window_present(GTK_WINDOW(w));
}
static void find_code(GTask *t, void *o, void *data, GCancellable *x) { (void)o; (void)x; g_task_return_pointer(t, computers_code(data), g_free); }
static void connect_phone(void) {
    launcher_say("Asking your computers for their codes…");
    GTask *t = g_task_new(NULL, NULL, got_code, NULL);
    g_task_set_task_data(t, g_ptr_array_copy(computers, NULL, NULL), (GDestroyNotify)g_ptr_array_unref);
    g_task_run_in_thread(t, find_code);
    g_object_unref(t);
}

static gboolean on_closed(GtkWindow *w, void *u) { (void)w; (void)u; maybe_quit(); return FALSE; }
static void build(void) {
    rows = g_ptr_array_new_with_free_func(row_free);
    win = gtk_application_window_new(gtk);
    gtk_window_set_title(GTK_WINDOW(win), "AnyWin");
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);       // which also makes tiling window managers let it float
    gtk_window_set_hide_on_close(GTK_WINDOW(win), TRUE);
    gtk_widget_add_css_class(win, "launcher");
    GtkWidget *all = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0), *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *pop = gtk_popover_new(), *over = gtk_overlay_new();
    gtk_widget_set_size_request(all, 680, 460);
    entry = gtk_entry_new();
    gtk_widget_set_hexpand(entry, TRUE);
    more = gtk_menu_button_new();
    chips = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(chips, "linked");
    gtk_widget_set_valign(chips, GTK_ALIGN_CENTER);
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(more), "list-add-symbolic");
    gtk_widget_set_tooltip_text(more, "Computers");
    gtk_widget_set_valign(more, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(more, "flat");
    g_signal_connect(pop, "show", G_CALLBACK(on_menu), NULL);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(more), pop);
    gtk_widget_set_margin_start(top, 8); gtk_widget_set_margin_end(top, 10); gtk_widget_set_margin_top(top, 6); gtk_widget_set_margin_bottom(top, 6);
    gtk_box_append(GTK_BOX(top), entry); gtk_box_append(GTK_BOX(top), chips); gtk_box_append(GTK_BOX(top), more);
    list = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
    gtk_widget_set_focusable(list, FALSE);
    scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_widget_set_vexpand(over, TRUE);
    empty = gtk_label_new("");
    gtk_overlay_set_child(GTK_OVERLAY(over), scroll);
    gtk_overlay_add_overlay(GTK_OVERLAY(over), empty);
    foot = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(foot), 0);
    gtk_label_set_ellipsize(GTK_LABEL(foot), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(foot, "foot");
    gtk_widget_set_margin_start(foot, 18); gtk_widget_set_margin_end(foot, 18); gtk_widget_set_margin_top(foot, 6); gtk_widget_set_margin_bottom(foot, 8);
    gtk_box_append(GTK_BOX(all), top);
    gtk_box_append(GTK_BOX(all), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(all), over);
    gtk_box_append(GTK_BOX(all), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *low = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0), *ph = gtk_button_new_with_label("Connect a Phone…");
    gtk_widget_set_hexpand(foot, TRUE);
    gtk_widget_add_css_class(ph, "flat"); gtk_widget_add_css_class(ph, "foot");
    gtk_widget_set_focusable(ph, FALSE);
    gtk_widget_set_margin_end(ph, 8);
    gtk_widget_set_valign(ph, GTK_ALIGN_CENTER);
    g_signal_connect(ph, "clicked", G_CALLBACK(connect_phone), NULL);
    gtk_box_append(GTK_BOX(low), foot); gtk_box_append(GTK_BOX(low), ph);
    gtk_box_append(GTK_BOX(all), low);
    gtk_window_set_child(GTK_WINDOW(win), all);
    GtkEventController *k = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(k, GTK_PHASE_CAPTURE);
    g_signal_connect(k, "key-pressed", G_CALLBACK(on_key), NULL);
    gtk_widget_add_controller(entry, k);
    g_signal_connect(entry, "changed", G_CALLBACK(on_type), NULL);
    g_signal_connect(list, "row-activated", G_CALLBACK(on_row), NULL);
    g_signal_connect(win, "close-request", G_CALLBACK(on_closed), NULL);
}
void launcher_show(void) {
    if (!win) build();
    choosing = NULL;
    g_clear_pointer(&said, g_free);
    clear();
    for (guint i = 0; i < computers->len; i++) if (((struct computer *)computers->pdata[i])->up) computer_ask_apps(computers->pdata[i]);        // what is installed now, not what was
    gtk_window_present(GTK_WINDOW(win));
    gtk_widget_grab_focus(entry);
}
// Something the server wants to tell.
void launcher_say(const char *text) {
    if (!launcher_visible()) launcher_show();
    g_free(said);
    said = g_strdup(text);
    fill();
}

char *launcher_dump(void) {
    GString *s = g_string_new(NULL);
    for (guint i = 0; rows && i < rows->len; i++) { struct row *r = rows->pdata[i]; g_string_append_printf(s, "row%s %d %s [%s]\n", (int)i == selected() ? "*" : "", r->kind, r->title, r->note ? r->note : ""); }
    g_string_append_printf(s, "launcher visible=%d foot=%s\n", launcher_visible(), foot ? gtk_label_get_text(GTK_LABEL(foot)) : "");
    return g_string_free(s, FALSE);
}
void launcher_key(const char *what) {
    if (g_str_has_prefix(what, "type ")) { gtk_editable_set_text(GTK_EDITABLE(entry), what + 5); return; }
    guint v = 0;
    GdkModifierType m = 0;
    gtk_accelerator_parse(what, &v, &m);
    on_key(NULL, v, 0, m, NULL);
}
