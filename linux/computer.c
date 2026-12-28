// One server: how to reach it, and what is installed there.
#include "app.h"
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

GPtrArray *computers;
static uint32_t next_index = 1;

char *config_path(const char *name) {
    char *dir = g_build_filename(g_get_user_config_dir(), "anywin", NULL), *f = g_build_filename(dir, name, NULL);
    g_mkdir_with_parents(dir, 0700);
    g_free(dir);
    return f;
}
char **computers_saved(void) {
    char *f = config_path("computers"), *s = NULL;
    g_file_get_contents(f, &s, NULL, NULL);
    char **l = g_strsplit(s ? g_strstrip(s) : "", "\n", -1);
    g_free(s);
    g_free(f);
    return l;
}
void computers_save(void) {
    if (g_getenv("ANYWIN_SERVER")) return;
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < computers->len; i++) g_string_append_printf(s, "%s\n", ((struct computer *)computers->pdata[i])->spec);
    char *f = config_path("computers");
    g_file_set_contents_full(f, s->str, s->len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);       // a code is a key
    g_free(f);
    g_string_free(s, TRUE);
}

static bool parse_code(const char *s, char addr[64], int *port, uint64_t *token) {
    unsigned long long t;
    if (sscanf(s, "anywin://pair/%63[^/]/%d/%llx", addr, port, &t) != 3) return false;
    *token = t;
    return true;
}
static bool parse_info(const char *s, char addr[64], int *port, uint64_t *token) {
    unsigned long long t;
    if (!s || sscanf(s, "%63s %d %llx", addr, port, &t) != 3) return false;
    *token = t;
    return true;
}
bool computer_find(struct computer *c, bool fresh, char addr[64], int *port, uint64_t *token) {
    if (parse_code(c->spec, addr, port, token)) return true;
    char *file = g_build_filename(c->dir, "server", NULL), *s = NULL;
    // Kept from last time, so that opening again is instant.
    bool ok = !fresh && g_file_get_contents(file, &s, NULL, NULL) && parse_info(s, addr, port, token);
    if (!ok) {
        g_clear_pointer(&s, g_free);
        const char *argv[] = {"ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "--", c->spec,
            "sh -c 'if [ \"$(uname)\" = Darwin ]; then f=~/.cache/anywin/info; pgrep -x anywin >/dev/null || { rm -f $f; open -g ~/Applications/AnyWin.app || open -g -a AnyWin; }; "
            "else f=$XDG_RUNTIME_DIR/anywin/info; systemctl --user start anywin; fi; "
            "for i in $(seq 100); do [ -s $f ] && break; sleep 0.05; done; cat $f'", NULL};
        ok = g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &s, NULL, NULL, NULL) && parse_info(s, addr, port, token);
        if (ok) g_file_set_contents_full(file, s, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
        else fprintf(stderr, "anywin: can't reach %s over SSH\n", c->spec);
    }
    g_free(s);
    g_free(file);
    return ok;
}

bool computer_here(char addr[64], int *port, uint64_t *token) {
    char *f = g_build_filename(g_get_user_runtime_dir(), "anywin", "info", NULL), *s = NULL;
    bool ok = g_file_get_contents(f, &s, NULL, NULL) && parse_info(s, addr, port, token);
    g_free(s);
    g_free(f);
    return ok;
}
char *computers_code(GPtrArray *list) {
    GString *o = g_string_new("anywin://pair");
    char addr[64], mine[64] = "";
    int port;
    uint64_t token;
    if (computer_here(mine, &port, &token)) g_string_append_printf(o, "/%s/%d/%" G_GINT64_MODIFIER "x", mine, port, token);
    for (guint i = 0; i < list->len; i++)
        if (computer_find(list->pdata[i], true, addr, &port, &token) && strcmp(addr, mine)) g_string_append_printf(o, "/%s/%d/%" G_GINT64_MODIFIER "x", addr, port, token);
    bool none = !strcmp(o->str, "anywin://pair");
    return g_string_free(o, none);
}

// ---------- apps ----------

static void app_free(void *p) { struct app *a = p; g_free(a->id); g_free(a->name); g_free(a->words); g_free(a->icon); g_clear_object(&a->tex); g_free(a); }
static void info_free(void *p) { struct info *i = p; g_free(i->app); g_free(i->title); g_free(i); }

static bool read_apps(struct computer *c) {
    char *f = g_build_filename(c->dir, "apps", "apps.tsv", NULL), *s = NULL;
    bool ok = g_file_get_contents(f, &s, NULL, NULL);
    if (ok) {
        g_ptr_array_set_size(c->apps, 0);
        char **l = g_strsplit(s, "\n", -1);
        for (int i = 0; l[i]; i++) {
            char **w = g_strsplit(l[i], "\t", 3);
            if (w[0] && *w[0] && w[1] && !strchr(w[0], '/')) {
                struct app *a = g_new0(struct app, 1);
                a->id = g_strdup(w[0]); a->name = g_strdup(w[1]); a->words = g_strdup(w[2] ? w[2] : "");
                char *png = g_strdup_printf("%s.png", w[0]);
                a->icon = g_build_filename(c->dir, "apps", "icons", png, NULL);
                g_free(png);
                g_ptr_array_add(c->apps, a);
            }
            g_strfreev(w);
        }
        g_strfreev(l);
        g_free(s);
    }
    g_free(f);
    return ok && c->apps->len;
}
// Asks what is installed. The answer is just a number if nothing changed.
void computer_ask_apps(struct computer *c) { link_send(c->link, 'a', &c->sum, 4); }

struct unpack { struct computer *c; uint32_t sum; char *tar, *dir; };
static void unpacked(GObject *o, GAsyncResult *r, void *u) {
    struct unpack *x = u;
    struct computer *c = x->c;
    char *old = g_build_filename(c->dir, "apps", NULL), *n = g_strdup_printf("%u", x->sum), *f = g_build_filename(c->dir, "sum", NULL);
    char *tsv = g_build_filename(x->dir, "apps.tsv", NULL);
    if (g_subprocess_wait_check_finish(G_SUBPROCESS(o), r, NULL) && g_file_test(tsv, G_FILE_TEST_EXISTS) && g_ptr_array_find(computers, c, NULL)) {
        const char *rm[] = {"rm", "-rf", "--", old, NULL};
        g_spawn_sync(NULL, (char **)rm, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
        if (g_rename(x->dir, old) == 0 && read_apps(c)) { c->sum = x->sum; g_file_set_contents(f, n, -1, NULL); launcher_changed(); }
    }
    g_unlink(x->tar);
    g_free(old); g_free(n); g_free(f); g_free(tsv); g_free(x->tar); g_free(x->dir); g_free(x);
}
void computer_got_apps(struct computer *c, const uint8_t *d, size_t n) {
    if (n <= 4) return;
    struct unpack *x = g_new0(struct unpack, 1);
    x->c = c;
    memcpy(&x->sum, d, 4);
    x->dir = g_build_filename(c->dir, "new-XXXXXX", NULL);
    if (!g_mkdtemp(x->dir)) { g_free(x->dir); g_free(x); return; }
    x->tar = g_strconcat(x->dir, ".tgz", NULL);
    g_file_set_contents(x->tar, (const char *)d + 4, n - 4, NULL);
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "tar", "--no-same-owner", "-xzf", x->tar, "-C", x->dir, NULL);
    if (p) { g_subprocess_wait_check_async(p, NULL, unpacked, x); g_object_unref(p); }
}

GPtrArray *computer_windows(struct computer *c, const char *app) {
    GPtrArray *a = g_ptr_array_new();
    GHashTableIter it;
    void *v;
    g_hash_table_iter_init(&it, c->known);
    while (g_hash_table_iter_next(&it, NULL, &v)) if (!app || !g_ascii_strcasecmp(((struct info *)v)->app, app)) g_ptr_array_add(a, v);
    for (guint i = 1; i < a->len; i++) for (guint j = i; j && ((struct info *)a->pdata[j])->id < ((struct info *)a->pdata[j - 1])->id; j--) { void *t = a->pdata[j]; a->pdata[j] = a->pdata[j - 1]; a->pdata[j - 1] = t; }
    return a;
}
const struct app *computer_app(struct computer *c, const char *id) {
    for (guint i = 0; i < c->apps->len; i++) if (!g_ascii_strcasecmp(((struct app *)c->apps->pdata[i])->id, id)) return c->apps->pdata[i];
    return NULL;
}

// ---------- link: its thread hands everything over to the main one ----------

struct event { struct computer *c; int what; uint8_t type; size_t n; uint8_t d[]; };
enum { UP, DOWN, TAKEN, MESSAGE };
static gboolean deliver(void *p) {
    struct event *e = p;
    struct computer *c = e->c;
    if (!g_ptr_array_find(computers, c, NULL)) return G_SOURCE_REMOVE;
    if (e->what == MESSAGE) message(c, e->type, e->d, e->n);
    else { c->taken = e->what == TAKEN; c->up = e->what == UP; linked(c, c->up); }
    return G_SOURCE_REMOVE;
}
static void hand_over(void *me, int what, uint8_t type, const uint8_t *d, size_t n) {
    struct event *e = g_malloc(sizeof *e + n);
    e->c = me; e->what = what; e->type = type; e->n = n;
    if (n) memcpy(e->d, d, n);
    g_idle_add_full(G_PRIORITY_HIGH, deliver, e, g_free);
}
static void on_up(void *me) { sound_reset(((struct computer *)me)->sound); hand_over(me, UP, 0, NULL, 0); }
static void on_down(void *me) { hand_over(me, DOWN, 0, NULL, 0); }
static void on_taken(void *me) { hand_over(me, TAKEN, 0, NULL, 0); }
static void on_message(void *me, uint8_t type, const uint8_t *d, size_t n) { hand_over(me, MESSAGE, type, d, n); }
static void on_picture(void *me, struct picture *p) { p->win = ((struct computer *)me)->index << 24 | (p->win & 0xffffff); arrived(me, p); }
static void on_sound(void *me, const uint8_t *d, size_t n) { sound_got(((struct computer *)me)->sound, d, n); }
static bool on_find(void *me, bool fresh, char addr[64], int *port, uint64_t *token) { return computer_find(me, fresh, addr, port, token); }
static const struct link_handler links = {on_up, on_down, on_taken, on_message, on_picture, on_sound, on_find};

struct computer *computer_of(uint32_t id) {
    for (guint i = 0; i < computers->len; i++) if (((struct computer *)computers->pdata[i])->index == id >> 24) return computers->pdata[i];
    return NULL;
}
void computer_named(struct computer *c, const char *os, const char *name) {
    c->mac = !strcmp(os, "mac");
    if (*name) { g_free(c->name); c->name = g_strdup(name); if (g_str_has_suffix(c->name, ".local")) c->name[strlen(c->name) - 6] = 0; }
    char *f = g_build_filename(c->dir, "name", NULL), *s = g_strdup_printf("%s\n%s\n", os, c->name);
    g_file_set_contents(f, s, -1, NULL);
    g_free(f); g_free(s);
}
struct computer *computer_add(const char *spec, uint64_t device) {
    struct computer *c = g_new0(struct computer, 1);
    char addr[64], *s = NULL;
    int port;
    uint64_t token;
    c->index = next_index++;
    c->spec = g_strdup(spec);
    bool code = parse_code(spec, addr, &port, &token);
    c->name = g_strdup(code ? addr : spec);
    char *safe = code ? g_strdup_printf("%s-%d", addr, port) : g_strdup(spec);        // the key stays out of names of folders
    g_strcanon(safe, G_CSET_A_2_Z G_CSET_a_2_z G_CSET_DIGITS "._-", '_');
    c->dir = g_build_filename(g_get_user_cache_dir(), "anywin", "computers", safe, NULL);
    g_free(safe);
    g_mkdir_with_parents(c->dir, 0700);
    c->known = g_hash_table_new_full(NULL, NULL, NULL, info_free);
    c->seen = g_hash_table_new(NULL, NULL);
    c->apps = g_ptr_array_new_with_free_func(app_free);
    c->wanted = g_ptr_array_new_with_free_func(g_free);
    char *f = g_build_filename(c->dir, "name", NULL);
    if (g_file_get_contents(f, &s, NULL, NULL)) {
        char **l = g_strsplit(s, "\n", 3);
        if (l[0] && l[1] && *l[1]) { c->mac = !strcmp(l[0], "mac"); g_free(c->name); c->name = g_strdup(l[1]); }
        g_strfreev(l);
        g_clear_pointer(&s, g_free);
    }
    g_free(f);
    f = g_build_filename(c->dir, "sum", NULL);
    if (read_apps(c) && g_file_get_contents(f, &s, NULL, NULL)) { c->sum = strtoul(s, NULL, 10); g_free(s); }
    g_free(f);
    c->sound = sound_new();
    c->link = link_new(&links, c, device);
    g_ptr_array_add(computers, c);
    link_start(c->link);
    return c;
}
// Its threads may still be busy with it, so the little it holds stays.
void computer_remove(struct computer *c) {
    close_windows_of(c);
    link_stop(c->link);
    g_ptr_array_remove(computers, c);
    computers_save();
    launcher_changed();
}
