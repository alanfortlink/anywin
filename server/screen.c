// anywin-screen: the whole Hyprland desktop as one window. It is an ordinary app of anywin's: it takes pictures of
// the screen that has the focus there, shows them, and passes keys, mouse and clipboard on to the desktop.
//
// "Far" is the desktop (Hyprland), "near" is anywin, whose windows the viewer shows. Pictures stay on the GPU.
#define _GNU_SOURCE
#include "cursor-shape-v1-client.h"
#include "ext-data-control-v1-client.h"
#include "ext-image-capture-source-v1-client.h"
#include "ext-image-copy-capture-v1-client.h"
#include "linux-dmabuf-v1-client.h"
#include "single-pixel-buffer-v1-client.h"
#include "viewporter-client.h"
#include "virtual-input-client.h"
#include "xdg-shell-client.h"
#include <dirent.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>

#define OURS "application/x-anywin-screen"     // marks what we put on a clipboard, so it does not come back

static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000u + t.tv_nsec / 1000000; }
static void die(const char *s) { fprintf(stderr, "anywin-screen: %s\n", s); exit(1); }
static void ignore() {}

// near
static struct wl_display *near;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wp_viewporter *viewporter;
static struct wp_single_pixel_buffer_manager_v1 *pixels;
static struct zwp_linux_dmabuf_v1 *near_dmabuf;
static struct wp_cursor_shape_manager_v1 *shapes;
static struct wp_cursor_shape_device_v1 *shape;
static struct wl_seat *near_seat;
static struct wl_pointer *pointer;
static struct wl_keyboard *keys;
static struct wl_data_device_manager *near_data;
static struct wl_data_device *near_device;
static struct xdg_wm_base *shell;
static struct xdg_toplevel *top;
static struct wl_surface *back, *pic;
static struct wl_subsurface *pic_sub;
static struct wp_viewport *back_view, *pic_view;
static int bound_w, bound_h, asked_w, asked_h, win_w, win_h;
static int pic_x, pic_y, pic_w, pic_h;          // where the desktop is in the window
static bool ready_for_more = true;              // the last picture was taken

// far
static struct wl_display *far;
static struct wl_shm *far_shm;
static struct wl_seat *far_seat;
static struct wl_pointer *far_pointer;
static struct zwp_linux_dmabuf_v1 *far_dmabuf;
static struct ext_output_image_capture_source_manager_v1 *sources;
static struct ext_image_copy_capture_manager_v1 *copier;
static struct zwlr_virtual_pointer_manager_v1 *mice;
static struct zwp_virtual_keyboard_manager_v1 *keyboards;
static struct zwlr_virtual_pointer_v1 *mouse;
static struct zwp_virtual_keyboard_v1 *typist;
static struct ext_data_control_manager_v1 *far_data;
static struct ext_data_control_device_v1 *far_device;
static struct screen { struct wl_output *o; uint32_t reg; char name[64]; int w, h; struct screen *next; } *screens, *cur;
static char hypr[91];                          // directory of Hyprland's sockets
static bool have_keymap;

static double far_scale = 1;                    // of the screen shown
static float finger = 1;                        // see finger_scale in main.c

// ---------- asking Hyprland ----------

static int hypr_socket(const char *name) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", hypr, name);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, (void *)&a, sizeof a) < 0) { close(fd); fd = -1; }
    return fd;
}
static bool hypr_ask(const char *q, char *out, size_t cap) {
    int fd = hypr_socket(".socket.sock");
    if (fd < 0) return false;
    struct timeval t = {1, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    size_t n = 0;
    if (write(fd, q, strlen(q)) > 0)
        for (ssize_t k; n < cap - 1 && (k = read(fd, out + n, cap - 1 - n)) > 0;) n += k;
    out[n] = 0;
    close(fd);
    return n > 0;
}

// The newest Hyprland that is running. Its lock file has its process and its Wayland socket.
static bool find_hyprland(char *sock, size_t cap) {
    char dir[150], path[600];
    snprintf(dir, sizeof dir, "%s/hypr", getenv("XDG_RUNTIME_DIR"));
    DIR *d = opendir(dir);
    struct dirent *e;
    time_t best = 0;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s/hyprland.lock", dir, e->d_name);
        FILE *f = fopen(path, "r");
        struct stat st;
        int pid = 0;
        char name[64] = "";
        if (!f) continue;
        if (fscanf(f, "%d %63s", &pid, name) == 2 && pid > 1 && !kill(pid, 0) && !fstat(fileno(f), &st) && st.st_mtime >= best) {
            best = st.st_mtime;
            snprintf(sock, cap, "%s", name);
            snprintf(hypr, sizeof hypr, "%.24s/%.65s", dir, e->d_name);
        }
        fclose(f);
    }
    if (d) closedir(d);
    return best;
}

static void check_scale(const char *name) {
    char r[16384], find[90], *p;
    snprintf(find, sizeof find, "\"name\": \"%s\"", name);
    if (hypr_ask("j/monitors", r, sizeof r) && (p = strstr(r, find)) && (p = strstr(p, "\"scale\": "))) far_scale = strtod(p + 9, NULL);
    if (!(far_scale >= 0.25 && far_scale <= 10)) far_scale = 1;
}

static void check_finger(void) {
    char r[8192], path[4200], exe[4096];
    finger = 1;
    if (!hypr_ask("j/activewindow", r, sizeof r)) return;
    char *p = strstr(r, "\"pid\":");
    if (!p) return;
    if (strstr(r, "\"xwayland\": true")) { finger = 15.f / 53; return; }
    snprintf(path, sizeof path, "/proc/%d/exe", atoi(p + 6));
    ssize_t n = readlink(path, exe, sizeof exe - 1);
    if (n <= 0) return;
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (slash) *slash = 0;
    snprintf(path, sizeof path, "%s/chrome_100_percent.pak", exe);
    if (!access(path, F_OK)) finger = 1 / 7.5f;
}

// ---------- pictures ----------

struct picture { struct wl_buffer *near, *far; struct gbm_bo *bo; bool busy, stale; };
static struct picture pics[3], *taking;
static struct gbm_device *gbm;
static dev_t gbm_dev;
static struct ext_image_capture_source_v1 *source;
static struct ext_image_copy_capture_session_v1 *session;
static struct ext_image_copy_capture_frame_v1 *frame;
static uint32_t retry_at;

struct limits { int w, h; dev_t dev; uint32_t fourcc; uint64_t mods[64]; int num_mods; bool shm_argb; };
static struct limits lim, next_lim;
static bool lim_ok;

static void place(void) {
    if (!cur || !lim.w || !win_w) return;
    double f = (double)win_w / lim.w, g = (double)win_h / lim.h;
    if (g < f) f = g;
    pic_w = lim.w * f + 0.5; pic_h = lim.h * f + 0.5;
    if (pic_w < 1) pic_w = 1;
    if (pic_h < 1) pic_h = 1;
    pic_x = (win_w - pic_w) / 2; pic_y = (win_h - pic_h) / 2;
    wp_viewport_set_destination(back_view, win_w, win_h);
    wp_viewport_set_destination(pic_view, pic_w, pic_h);
    wl_subsurface_set_position(pic_sub, pic_x, pic_y);
    wl_surface_commit(pic);
    wl_surface_commit(back);
}

static void drop_picture(struct picture *p) {
    if (p->near) wl_buffer_destroy(p->near);
    if (p->far) wl_buffer_destroy(p->far);
    if (p->bo) gbm_bo_destroy(p->bo);
    *p = (struct picture){0};
}
static void on_release(void *d, struct wl_buffer *b) { (void)b; struct picture *p = d; p->busy = false; if (p->stale) drop_picture(p); }
static const struct wl_buffer_listener release_listener = {on_release};

static struct wl_buffer *import(struct zwp_linux_dmabuf_v1 *to, struct gbm_bo *bo) {
    struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(to);
    uint64_t mod = gbm_bo_get_modifier(bo);
    for (int i = 0; i < gbm_bo_get_plane_count(bo); i++) {
        int fd = gbm_bo_get_fd_for_plane(bo, i);
        zwp_linux_buffer_params_v1_add(p, fd, i, gbm_bo_get_offset(bo, i), gbm_bo_get_stride_for_plane(bo, i), mod >> 32, mod);
        close(fd);
    }
    struct wl_buffer *b = zwp_linux_buffer_params_v1_create_immed(p, gbm_bo_get_width(bo), gbm_bo_get_height(bo), gbm_bo_get_format(bo), 0);
    zwp_linux_buffer_params_v1_destroy(p);
    return b;
}

static bool make_picture(struct picture *p) {
    if (!gbm || gbm_dev != lim.dev) {
        drmDevice *dev = NULL;
        if (gbm) return false;                  // another GPU than before: not handled
        if (drmGetDeviceFromDevId(lim.dev, 0, &dev) || !(dev->available_nodes & 1 << DRM_NODE_RENDER)) die("can't find the desktop's GPU");
        int fd = open(dev->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
        drmFreeDevice(&dev);
        gbm = fd < 0 ? NULL : gbm_create_device(fd);
        if (!gbm) die("can't use the GPU");
        gbm_dev = lim.dev;
    }
    p->bo = gbm_bo_create_with_modifiers2(gbm, lim.w, lim.h, lim.fourcc, lim.mods, lim.num_mods, GBM_BO_USE_RENDERING);
    if (!p->bo) return false;
    p->far = import(far_dmabuf, p->bo);
    p->near = import(near_dmabuf, p->bo);
    wl_buffer_add_listener(p->near, &release_listener, p);
    return true;
}

static void on_shown(void *d, struct wl_callback *c, uint32_t t) { (void)d; (void)t; wl_callback_destroy(c); ready_for_more = true; }
static const struct wl_callback_listener shown_listener = {on_shown};

static void end_frame(void) {
    if (frame) ext_image_copy_capture_frame_v1_destroy(frame);
    frame = NULL;
    taking = NULL;
}
static void on_frame_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
    (void)d; (void)f;
    struct picture *p = taking;
    end_frame();
    p->busy = true;
    ready_for_more = false;
    wl_callback_add_listener(wl_surface_frame(pic), &shown_listener, NULL);
    wl_surface_attach(pic, p->near, 0, 0);
    wl_surface_damage_buffer(pic, 0, 0, lim.w, lim.h);
    wl_surface_commit(pic);
}
static void on_frame_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t why) {
    (void)d; (void)f;
    end_frame();
    if (why != EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) retry_at = (now_ms() + 300) | 1;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    .transform = ignore, .damage = ignore, .presentation_time = ignore, .ready = on_frame_ready, .failed = on_frame_failed};

static void step(void) {
    if (retry_at && (int32_t)(now_ms() - retry_at) < 0) return;
    retry_at = 0;
    if (!session || !lim_ok || frame || !ready_for_more || !win_w) return;
    struct picture *p = NULL;
    for (int i = 0; i < 3 && !p; i++) if (!pics[i].busy) p = &pics[i];
    if (!p) return;
    if (!p->bo && !make_picture(p)) die("can't make a picture for the desktop");
    taking = p;
    frame = ext_image_copy_capture_session_v1_create_frame(session);
    ext_image_copy_capture_frame_v1_add_listener(frame, &frame_listener, NULL);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, p->far);
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, lim.w, lim.h);
    ext_image_copy_capture_frame_v1_capture(frame);
}

static void on_size(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) { (void)s; struct limits *l = d; l->w = w; l->h = h; }
static void on_shm(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f) { (void)s; struct limits *l = d; if (f == WL_SHM_FORMAT_ARGB8888) l->shm_argb = true; }
static void on_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) { (void)s; struct limits *l = d; if (a->size == sizeof l->dev) memcpy(&l->dev, a->data, sizeof l->dev); }
static void on_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f, struct wl_array *mods) {
    (void)s;
    struct limits *l = d;
    if (l->fourcc == DRM_FORMAT_XRGB8888 || (f != DRM_FORMAT_XRGB8888 && f != DRM_FORMAT_ARGB8888)) return;
    l->fourcc = f;
    l->num_mods = mods->size / 8 < 64 ? mods->size / 8 : 64;
    memcpy(l->mods, mods->data, l->num_mods * 8);
}
static void on_limits(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)d; (void)s;
    if (!next_lim.fourcc || !next_lim.w) die("the desktop offers no picture that can be used");
    if (memcmp(&lim, &next_lim, sizeof lim)) {
        for (int i = 0; i < 3; i++) if (pics[i].busy || &pics[i] == taking) pics[i].stale = true; else drop_picture(&pics[i]);
        lim = next_lim;
    }
    next_lim = (struct limits){0};
    lim_ok = true;
    // A phone shows the desktop in its own shape, which it learns from the smallest size.
    static int shape_w, shape_h;
    if (top && (shape_w != lim.w || shape_h != lim.h)) {
        shape_w = lim.w; shape_h = lim.h;
        xdg_toplevel_set_min_size(top, lim.w / 10, lim.h / 10);
        wl_surface_commit(back);
        xdg_toplevel_set_title(top, "Entire Screen");       // has anywin tell the viewer
    }
    if (cur) check_scale(cur->name);
    place();
}
static void on_stopped(void *d, struct ext_image_copy_capture_session_v1 *s);
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    .buffer_size = on_size, .shm_format = on_shm, .dmabuf_device = on_device, .dmabuf_format = on_format, .done = on_limits, .stopped = on_stopped};

// ---------- the desktop's cursor ----------

// Hyprland paints its cursor into the picture, where it would trail behind the viewer's own, and tells others only
// the hotspot of a theme's cursor, not its shape. So while the window is open the desktop uses a theme that can't be
// seen and has a hotspot of its own for each shape. The viewer then shows its own cursor in that shape.
#define THEME "anywin-none"
#define CUR 48
static const char *const shape_names[] = {      // in the order of wp_cursor_shape_device_v1, from 1
    "default", "context-menu", "help", "pointer", "progress", "wait", "cell", "crosshair", "text", "vertical-text", "alias", "copy",
    "move", "no-drop", "not-allowed", "grab", "grabbing", "e-resize", "n-resize", "ne-resize", "nw-resize", "s-resize", "se-resize",
    "sw-resize", "w-resize", "ew-resize", "ns-resize", "nesw-resize", "nwse-resize", "col-resize", "row-resize", "all-scroll", "zoom-in", "zoom-out"};
#define SHAPES (int)(sizeof shape_names / sizeof *shape_names)

static bool write_theme(void) {
    char dir[300], path[400];
    const char *home = getenv("HOME");
    if (!home) return false;
    snprintf(dir, sizeof dir, "%s/.local/share/icons/" THEME, home);
    for (char *c = dir + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/index.theme", dir);
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fputs("[Icon Theme]\nName=" THEME "\nComment=Used by anywin-screen while its window is open\nHidden=true\n", f);
    fclose(f);
    strcat(dir, "/cursors");
    mkdir(dir, 0755);
    for (int i = 0; i < SHAPES; i++) {          // Xcursor files with one clear picture
        uint32_t head[] = {0x72756358, 16, 0x10000, 1, 0xfffd0002, CUR, 28, 36, 0xfffd0002, CUR, 1, CUR, CUR, 4 + i % 8 * 5, 4 + i / 8 * 5, 0};
        static const uint32_t clear[CUR * CUR];
        snprintf(path, sizeof path, "%s/%s", dir, shape_names[i]);
        if (!(f = fopen(path, "w"))) return false;
        fwrite(head, sizeof head, 1, f);
        fwrite(clear, sizeof clear, 1, f);
        if (fclose(f)) return false;
    }
    return true;
}

static void hide_far_cursor(void) {
    char theme[100] = "", r[300], cmd[200];
    int size = 0, alive[2];
    FILE *f = popen("gsettings get org.gnome.desktop.interface cursor-theme; gsettings get org.gnome.desktop.interface cursor-size", "r");
    if (f) { if (fscanf(f, " '%99[^']' %d", theme, &size) != 2) size = 0; pclose(f); }
    if (!*theme || !strcmp(theme, THEME)) strcpy(theme, "default");
    if (size < 8 || size > 256) size = 24;
    if (!hypr_ask("j/getoption cursor:sync_gsettings_theme", r, sizeof r)) return;
    bool sync = strstr(r, "true") || strstr(r, "\"int\": 1");
    if (!write_theme() || pipe2(alive, O_CLOEXEC) < 0) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (!pid) {                                 // stays until we are gone, however that happens, and puts it back
        setsid();
        // Stopping the service tells every process in it to end: this one first has to finish its job.
        signal(SIGTERM, SIG_IGN); signal(SIGINT, SIG_IGN); signal(SIGHUP, SIG_IGN);
        close(alive[1]);
        for (int i = 3; i < 256; i++) if (i != alive[0]) close(i);
        char c;
        while (read(alive[0], &c, 1) < 0 && errno == EINTR) ;
        snprintf(cmd, sizeof cmd, "setcursor %s %d", theme, size);
        hypr_ask(cmd, r, sizeof r);
        if (sync) hypr_ask("eval hl.config({cursor={sync_gsettings_theme=true}})", r, sizeof r);
        _exit(0);
    }
    close(alive[0]);
    // Without this, every GTK app of this user would lose its cursor too.
    if (sync && (!hypr_ask("eval hl.config({cursor={sync_gsettings_theme=false}})", r, sizeof r) || strncmp(r, "ok", 2))) { close(alive[1]); return; }
    snprintf(cmd, sizeof cmd, "setcursor " THEME " %d", size);
    hypr_ask(cmd, r, sizeof r);
}

static struct ext_image_copy_capture_cursor_session_v1 *cur_session;
static struct ext_image_copy_capture_session_v1 *cur_pics;
static struct ext_image_copy_capture_frame_v1 *cur_frame;
static struct limits cur_lim, cur_next;
static struct { struct wl_buffer *b; int w, h; void *px; } cur_buf;
static int hot_x, hot_y;
static bool own_picture;                        // the app under the mouse drew its own cursor, which is in the picture
static bool inside;
static uint32_t enter_serial;

static void show_cursor(void) {
    if (!inside) return;
    if (own_picture) { wl_pointer_set_cursor(pointer, enter_serial, NULL, 0, 0); return; }
    // The hotspot comes divided by the screen's scale and without its fraction; steps of 5 leave room for that.
    int x = ((hot_x + 0.25) * far_scale - 4) / 5 + 0.5, y = ((hot_y + 0.25) * far_scale - 4) / 5 + 0.5, i = y * 8 + x;
    if (shape) wp_cursor_shape_device_v1_set_shape(shape, enter_serial, i >= 0 && i < SHAPES ? i + 1 : 1);
}
static void take_cursor(void);
static void on_cursor_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
    (void)d;
    ext_image_copy_capture_frame_v1_destroy(f);
    cur_frame = NULL;
    const uint32_t *px = cur_buf.px;
    bool clear = true, black = true;            // black: it is on another screen
    for (int i = 0; i < cur_buf.w * cur_buf.h; i++) { clear &= !(px[i] >> 24); black &= px[i] == 0xff000000; }
    if (!black) own_picture = !clear;
    show_cursor();
    take_cursor();
}
static void on_cursor_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t why) {
    (void)d; (void)why;                         // the next enter or change of size tries again
    ext_image_copy_capture_frame_v1_destroy(f);
    cur_frame = NULL;
}
static const struct ext_image_copy_capture_frame_v1_listener cursor_frame_listener = {
    .transform = ignore, .damage = ignore, .presentation_time = ignore, .ready = on_cursor_ready, .failed = on_cursor_failed};

static void take_cursor(void) {                 // done when the cursor changes
    if (!cur_pics || cur_frame || !cur_lim.w || !cur_lim.shm_argb) return;
    if (cur_buf.w != cur_lim.w || cur_buf.h != cur_lim.h) {
        if (cur_buf.b) { wl_buffer_destroy(cur_buf.b); munmap(cur_buf.px, cur_buf.w * cur_buf.h * 4); }
        int w = cur_lim.w, h = cur_lim.h, fd = memfd_create("cursor", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, w * h * 4) < 0) die("no memory for the cursor");
        cur_buf.px = mmap(NULL, w * h * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (cur_buf.px == MAP_FAILED) die("no memory for the cursor");
        struct wl_shm_pool *a = wl_shm_create_pool(far_shm, fd, w * h * 4);
        cur_buf.b = wl_shm_pool_create_buffer(a, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(a);
        close(fd);
        cur_buf.w = w; cur_buf.h = h;
    }
    cur_frame = ext_image_copy_capture_session_v1_create_frame(cur_pics);
    ext_image_copy_capture_frame_v1_add_listener(cur_frame, &cursor_frame_listener, NULL);
    ext_image_copy_capture_frame_v1_attach_buffer(cur_frame, cur_buf.b);
    ext_image_copy_capture_frame_v1_damage_buffer(cur_frame, 0, 0, cur_buf.w, cur_buf.h);
    ext_image_copy_capture_frame_v1_capture(cur_frame);
}
static void on_cursor_limits(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)d; (void)s;
    cur_lim = cur_next;
    cur_next = (struct limits){0};
    take_cursor();
}
static const struct ext_image_copy_capture_session_v1_listener cursor_limits_listener = {
    .buffer_size = on_size, .shm_format = on_shm, .dmabuf_device = on_device, .dmabuf_format = ignore, .done = on_cursor_limits, .stopped = ignore};
static void on_cursor_enter(void *d, struct ext_image_copy_capture_cursor_session_v1 *s) { (void)d; (void)s; take_cursor(); }
static void on_hotspot(void *d, struct ext_image_copy_capture_cursor_session_v1 *s, int32_t x, int32_t y) {
    (void)d; (void)s;
    hot_x = x; hot_y = y;
    show_cursor();
}
static const struct ext_image_copy_capture_cursor_session_v1_listener cursor_listener = {
    .enter = on_cursor_enter, .leave = ignore, .position = ignore, .hotspot = on_hotspot};

// ---------- which screen ----------

static void look_away(void) {
    end_frame();
    if (cur_frame) ext_image_copy_capture_frame_v1_destroy(cur_frame);
    if (cur_pics) ext_image_copy_capture_session_v1_destroy(cur_pics);
    if (cur_session) ext_image_copy_capture_cursor_session_v1_destroy(cur_session);
    if (session) ext_image_copy_capture_session_v1_destroy(session);
    if (source) ext_image_capture_source_v1_destroy(source);
    if (mouse) zwlr_virtual_pointer_v1_destroy(mouse);
    cur_frame = NULL; cur_pics = NULL; cur_session = NULL; session = NULL; source = NULL; mouse = NULL;
    lim_ok = false;
    cur = NULL;
}
static void look_at(struct screen *s) {
    if (s == cur || !s) return;
    look_away();
    cur = s;
    source = ext_output_image_capture_source_manager_v1_create_source(sources, s->o);
    session = ext_image_copy_capture_manager_v1_create_session(copier, source, 0);
    next_lim = cur_next = cur_lim = (struct limits){0};
    ext_image_copy_capture_session_v1_add_listener(session, &session_listener, &next_lim);
    cur_session = ext_image_copy_capture_manager_v1_create_pointer_cursor_session(copier, source, far_pointer);
    ext_image_copy_capture_cursor_session_v1_add_listener(cur_session, &cursor_listener, NULL);
    cur_pics = ext_image_copy_capture_cursor_session_v1_get_capture_session(cur_session);
    ext_image_copy_capture_session_v1_add_listener(cur_pics, &cursor_limits_listener, &cur_next);
    mouse = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(mice, far_seat, s->o);
}
static struct screen *named(const char *n) {
    for (struct screen *s = screens; s; s = s->next) if (!strcmp(s->name, n)) return s;
    return NULL;
}
static void look_at_focused(void) {
    char r[4096], *p, n[64] = "";
    if (hypr_ask("j/activeworkspace", r, sizeof r) && (p = strstr(r, "\"monitor\": \""))) sscanf(p + 12, "%63[^\"]", n);
    struct screen *s = named(n);
    look_at(s ? s : screens);
}
static void on_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)d; (void)s;
    look_away();                                // the screen went away or changed; main looks again
    retry_at = (now_ms() + 500) | 1;
}

static void on_events(int fd) {                 // Hyprland tells what happens, one line each
    static char b[8192];
    static size_t n;
    ssize_t k = read(fd, b + n, sizeof b - 1 - n);
    if (k <= 0) { if (k < 0 && errno == EAGAIN) return; die("the desktop is gone"); }
    b[n += k] = 0;
    char *line = b, *end;
    bool window = false;
    for (; (end = strchr(line, '\n')); line = end + 1) {
        *end = 0;
        if (!strncmp(line, "focusedmon>>", 12)) {
            char *comma = strchr(line, ',');
            if (comma) *comma = 0;
            look_at(named(line + 12));
        }
        window |= !strncmp(line, "activewindow>>", 14);
    }
    n -= line - b;
    memmove(b, line, n + 1);
    if (n == sizeof b - 1) n = 0;
    if (window) check_finger();
}

// ---------- mouse ----------

static uint32_t input_serial;            // 0 while the keyboard is elsewhere
static uint32_t pressed_buttons[8], pressed_keys[32];

static void hold(uint32_t *set, int cap, uint32_t code, bool down) {
    for (int i = 0; i < cap; i++) if (set[i] == code) { if (!down) set[i] = 0; return; }
    if (down) for (int i = 0; i < cap; i++) if (!set[i]) { set[i] = code; return; }
}
static void move_to(uint32_t t, double x, double y) {
    if (!mouse || !pic_w) return;
    x -= pic_x; y -= pic_y;                     // outside the picture counts as its edge
    x = x < 0 ? 0 : x > pic_w ? pic_w : x;
    y = y < 0 ? 0 : y > pic_h ? pic_h : y;
    zwlr_virtual_pointer_v1_motion_absolute(mouse, t, x * 64, y * 64, pic_w * 64, pic_h * 64);
}
static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)s;
    inside = true;
    enter_serial = serial;
    show_cursor();
    move_to(now_ms(), wl_fixed_to_double(x), wl_fixed_to_double(y));
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)p; (void)serial; (void)s;
    inside = false;
    for (int i = 0; i < 8; i++) if (pressed_buttons[i]) {
        if (mouse) zwlr_virtual_pointer_v1_button(mouse, now_ms(), pressed_buttons[i], 0);
        pressed_buttons[i] = 0;
    }
}
static void p_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; move_to(t, wl_fixed_to_double(x), wl_fixed_to_double(y)); }
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t b, uint32_t st) {
    (void)d; (void)p;
    if (input_serial) input_serial = serial;
    hold(pressed_buttons, 8, b, st);
    if (mouse) zwlr_virtual_pointer_v1_button(mouse, t, b, st);
}
static uint32_t axis_source;
static int notches[2];
static void p_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; axis_source = s; }
static void p_axis120(void *d, struct wl_pointer *p, uint32_t axis, int32_t v) { (void)d; (void)p; if (axis < 2) notches[axis] += v; }
static double scrolled[2];
static bool scrolls[2], stops[2];
static uint32_t scroll_time;
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis, wl_fixed_t v) { (void)d; (void)p; if (axis < 2) { scrolled[axis] += wl_fixed_to_double(v); scrolls[axis] = true; scroll_time = t; } }
static void p_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t axis) { (void)d; (void)p; if (axis < 2) { stops[axis] = true; scroll_time = t; } }
static void p_frame(void *d, struct wl_pointer *p) {
    (void)d; (void)p;
    if (!mouse) return;
    for (int a = 0; a < 2; a++) {
        bool by_finger = axis_source == WL_POINTER_AXIS_SOURCE_FINGER;
        if (scrolls[a] || stops[a]) zwlr_virtual_pointer_v1_axis_source(mouse, axis_source);
        if (scrolls[a]) {
            wl_fixed_t v = wl_fixed_from_double(scrolled[a] * (by_finger ? finger : 1));
            int whole = by_finger ? 0 : notches[a] / 120;
            if (whole) { zwlr_virtual_pointer_v1_axis_discrete(mouse, scroll_time, a, v, whole); notches[a] -= whole * 120; }
            else zwlr_virtual_pointer_v1_axis(mouse, scroll_time, a, v);
        }
        if (stops[a]) zwlr_virtual_pointer_v1_axis_stop(mouse, scroll_time, a);
        if (by_finger) notches[a] = 0;
        scrolls[a] = stops[a] = false;
        scrolled[a] = 0;
    }
    zwlr_virtual_pointer_v1_frame(mouse);
}
static const struct wl_pointer_listener pointer_listener = {.enter = p_enter, .leave = p_leave, .motion = p_motion, .button = p_button, .axis = p_axis,
    .frame = p_frame, .axis_source = p_source, .axis_stop = p_stop, .axis_discrete = ignore, .axis_value120 = p_axis120, .axis_relative_direction = ignore};

// ---------- clipboard: each side is offered what the other one has ----------

struct offer { void *o; int num; char *types[40]; bool ours; };
static struct offer *near_new, *near_offer, *far_new, *far_offer;
static bool far_waiting, far_first = true;

static void add_type(struct offer *o, const char *t) {
    if (!strcmp(t, OURS)) o->ours = true;
    if (o->num < 40) o->types[o->num++] = strdup(t);
}
static void free_offer(struct offer *o, bool is_near) {
    if (!o) return;
    if (is_near) wl_data_offer_destroy(o->o); else ext_data_control_offer_v1_destroy(o->o);
    for (int i = 0; i < o->num; i++) free(o->types[i]);
    free(o);
}

static void fs_send(void *d, struct ext_data_control_source_v1 *s, const char *type, int32_t fd) {
    (void)d; (void)s;
    if (near_offer) { wl_data_offer_receive(near_offer->o, type, fd); wl_display_flush(near); }
    close(fd);
}
static void fs_cancelled(void *d, struct ext_data_control_source_v1 *s) { (void)d; ext_data_control_source_v1_destroy(s); }
static const struct ext_data_control_source_v1_listener far_source_listener = {fs_send, fs_cancelled};

static void ns_send(void *d, struct wl_data_source *s, const char *type, int32_t fd) {
    (void)d; (void)s;
    if (far_offer) { ext_data_control_offer_v1_receive(far_offer->o, type, fd); wl_display_flush(far); }
    close(fd);
}
static void ns_cancelled(void *d, struct wl_data_source *s) { (void)d; wl_data_source_destroy(s); }
static const struct wl_data_source_listener near_source_listener = {.target = ignore, .send = ns_send, .cancelled = ns_cancelled,
    .dnd_drop_performed = ignore, .dnd_finished = ignore, .action = ignore};

static void give_near(void) {                   // needs the keyboard, so it may have to wait for it
    if (!far_waiting || !input_serial || !far_offer) return;
    far_waiting = false;
    struct wl_data_source *s = wl_data_device_manager_create_data_source(near_data);
    wl_data_source_add_listener(s, &near_source_listener, NULL);
    for (int i = 0; i < far_offer->num; i++) wl_data_source_offer(s, far_offer->types[i]);
    wl_data_source_offer(s, OURS);
    wl_data_device_set_selection(near_device, s, input_serial);
}

static void no_type(void *d, struct wl_data_offer *o, const char *t) { (void)o; add_type(d, t); }
static const struct wl_data_offer_listener near_offer_listener = {.offer = no_type, .source_actions = ignore, .action = ignore};
static void nd_offer(void *d, struct wl_data_device *dev, struct wl_data_offer *o) {
    (void)d; (void)dev;
    free_offer(near_new, true);
    near_new = calloc(1, sizeof *near_new);
    near_new->o = o;
    wl_data_offer_add_listener(o, &near_offer_listener, near_new);
}
static void nd_selection(void *d, struct wl_data_device *dev, struct wl_data_offer *o) {
    (void)d; (void)dev;
    struct offer *n = o ? near_new : NULL;
    if (n) near_new = NULL;
    if (n && n->ours) { free_offer(n, true); return; }
    free_offer(near_offer, true);
    near_offer = n;
    if (!n) return;
    struct ext_data_control_source_v1 *s = ext_data_control_manager_v1_create_data_source(far_data);
    ext_data_control_source_v1_add_listener(s, &far_source_listener, NULL);
    for (int i = 0; i < n->num; i++) ext_data_control_source_v1_offer(s, n->types[i]);
    ext_data_control_source_v1_offer(s, OURS);
    ext_data_control_device_v1_set_selection(far_device, s);
}
static const struct wl_data_device_listener near_device_listener = {.data_offer = nd_offer, .enter = ignore, .leave = ignore, .motion = ignore, .drop = ignore, .selection = nd_selection};

static void fo_type(void *d, struct ext_data_control_offer_v1 *o, const char *t) { (void)o; add_type(d, t); }
static const struct ext_data_control_offer_v1_listener far_offer_listener = {fo_type};
static void fd_offer(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)d; (void)dev;
    free_offer(far_new, false);
    far_new = calloc(1, sizeof *far_new);
    far_new->o = o;
    ext_data_control_offer_v1_add_listener(o, &far_offer_listener, far_new);
}
static void fd_selection(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)d; (void)dev;
    struct offer *n = o ? far_new : NULL;
    if (n) far_new = NULL;
    bool first = far_first;
    far_first = false;
    if (n && n->ours) { free_offer(n, false); far_waiting = false; return; }
    free_offer(far_offer, false);
    far_offer = n;
    far_waiting = n && !first;                  // what was copied there long ago does not replace the Mac's clipboard
    give_near();
}
static void fd_primary(void *d, struct ext_data_control_device_v1 *dev, struct ext_data_control_offer_v1 *o) {
    (void)d; (void)dev;
    if (o) { free_offer(far_new, false); far_new = NULL; }
}
static const struct ext_data_control_device_v1_listener far_device_listener = {fd_offer, fd_selection, ignore, fd_primary};

// ---------- keyboard ----------

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
    (void)d; (void)k;
    zwp_virtual_keyboard_v1_keymap(typist, format, fd, size);
    wl_display_flush(far);
    close(fd);
    have_keymap = true;
}
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t code, uint32_t st) {
    (void)d; (void)k;
    if (st > 1 || !have_keymap) return;
    input_serial = serial;
    hold(pressed_keys, 32, code, st);
    zwp_virtual_keyboard_v1_key(typist, t, code, st);
    give_near();
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *held) { (void)d; (void)k; (void)s; (void)held; input_serial = serial; give_near(); }
static void k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
    (void)d; (void)k; (void)serial; (void)s;
    input_serial = 0;
    for (int i = 0; i < 32; i++) if (pressed_keys[i]) { zwp_virtual_keyboard_v1_key(typist, now_ms(), pressed_keys[i], 0); pressed_keys[i] = 0; }
    if (have_keymap) zwp_virtual_keyboard_v1_modifiers(typist, 0, 0, 0, 0);
}
static void k_mods(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    (void)d; (void)k; (void)serial;
    if (have_keymap) zwp_virtual_keyboard_v1_modifiers(typist, dep, lat, lock, group);
}
static const struct wl_keyboard_listener keyboard_listener = {k_keymap, k_enter, k_leave, k_key, k_mods, ignore};

// ---------- the window ----------

static void on_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) { (void)d; (void)t; bound_w = w; bound_h = h; }
static void on_toplevel(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) { (void)d; (void)t; (void)st; asked_w = w; asked_h = h; }
static void on_close(void *d, struct xdg_toplevel *t) { (void)d; (void)t; exit(0); }
static const struct xdg_toplevel_listener toplevel_listener = {on_toplevel, on_close, on_bounds, ignore};

static void on_configure(void *d, struct xdg_surface *x, uint32_t serial) {
    (void)d;
    static bool filled;
    xdg_surface_ack_configure(x, serial);
    int w = asked_w, h = asked_h;
    if ((!w || !h) && !win_w) {                 // as large as fits, without bars
        double sw = cur && cur->w ? cur->w : 1600, sh = cur && cur->h ? cur->h : 900, f = 1;
        if (bound_w > 0 && bound_w / sw < f) f = bound_w / sw;
        if (bound_h > 60 && (bound_h - 30) / sh < f) f = (bound_h - 30) / sh;
        w = sw * f; h = sh * f;
    }
    if (w > 0 && h > 0) { win_w = w; win_h = h; }
    if (!filled) {
        filled = true;
        wl_surface_attach(back, wp_single_pixel_buffer_manager_v1_create_u32_rgba_buffer(pixels, 0, 0, 0, UINT32_MAX), 0, 0);
        wl_surface_damage_buffer(back, 0, 0, 1, 1);
    }
    wp_viewport_set_destination(back_view, win_w, win_h);
    wl_surface_commit(back);
    place();
}
static const struct xdg_surface_listener xdg_listener = {on_configure};
static void on_ping(void *d, struct xdg_wm_base *b, uint32_t serial) { (void)d; xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener ping_listener = {on_ping};

// ---------- connecting ----------

static void on_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t hz) { (void)o; (void)hz; struct screen *s = d; if (flags & 1) { s->w = w; s->h = h; } }
static void on_name(void *d, struct wl_output *o, const char *n) { (void)o; snprintf(((struct screen *)d)->name, 64, "%s", n); }
static const struct wl_output_listener output_listener = {.geometry = ignore, .mode = on_mode, .done = ignore, .scale = ignore, .name = on_name, .description = ignore};

#define TAKE(var, type, ver) if (!strcmp(name, type##_interface.name)) var = wl_registry_bind(r, id, &type##_interface, v < (ver) ? v : (ver))
static void near_global(void *d, struct wl_registry *r, uint32_t id, const char *name, uint32_t v) {
    (void)d;
    TAKE(compositor, wl_compositor, 5);
    TAKE(subcompositor, wl_subcompositor, 1);
    TAKE(viewporter, wp_viewporter, 1);
    TAKE(pixels, wp_single_pixel_buffer_manager_v1, 1);
    TAKE(near_dmabuf, zwp_linux_dmabuf_v1, 3);
    TAKE(shapes, wp_cursor_shape_manager_v1, 1);
    TAKE(near_seat, wl_seat, 9);
    TAKE(near_data, wl_data_device_manager, 3);
    TAKE(shell, xdg_wm_base, 4);
}
static void far_global(void *d, struct wl_registry *r, uint32_t id, const char *name, uint32_t v) {
    (void)d;
    TAKE(far_shm, wl_shm, 1);
    TAKE(far_seat, wl_seat, 5);
    TAKE(far_dmabuf, zwp_linux_dmabuf_v1, 3);
    TAKE(sources, ext_output_image_capture_source_manager_v1, 1);
    TAKE(copier, ext_image_copy_capture_manager_v1, 1);
    TAKE(mice, zwlr_virtual_pointer_manager_v1, 2);
    TAKE(keyboards, zwp_virtual_keyboard_manager_v1, 1);
    TAKE(far_data, ext_data_control_manager_v1, 1);
    if (!strcmp(name, "wl_output") && v >= 4) {
        struct screen *s = calloc(1, sizeof *s);
        s->reg = id;
            s->o = wl_registry_bind(r, id, &wl_output_interface, 4);
        s->next = screens;
        screens = s;
        wl_output_add_listener(s->o, &output_listener, s);
    }
}
static void far_gone(void *d, struct wl_registry *r, uint32_t id) {
    (void)d; (void)r;
    for (struct screen **p = &screens; *p; p = &(*p)->next) if ((*p)->reg == id) {
        struct screen *s = *p;
        if (s == cur) { look_away(); retry_at = (now_ms() + 500) | 1; }
        *p = s->next;
        wl_output_release(s->o);
        free(s);
        return;
    }
}
static const struct wl_registry_listener near_listener = {near_global, ignore}, far_listener = {far_global, far_gone};

// Sound of the desktop goes wherever its default output is; if that is not anywin's, copy it there.
static void copy_sound(void) {
    char sink[200] = "", prop[260];
    FILE *f = popen("timeout 3 pactl get-default-sink", "r");
    if (f) { if (fgets(sink, sizeof sink, f)) sink[strcspn(sink, "\n")] = 0; pclose(f); }
    if (!*sink || !strcmp(sink, "anywin")) return;
    pid_t parent = getpid();
    if (fork()) return;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != parent) _exit(0);
    unsetenv("PIPEWIRE_NODE");
    snprintf(prop, sizeof prop, "stream.capture.sink=true node.dont-reconnect=true");
    execlp("pw-loopback", "pw-loopback", "-C", sink, "-P", "anywin", "-i", prop, NULL);
    _exit(127);
}

int main(void) {
    char sock[64];
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    if (!getenv("XDG_RUNTIME_DIR") || !find_hyprland(sock, sizeof sock)) die("no Hyprland desktop is running");
    near = wl_display_connect(NULL);
    far = wl_display_connect(sock);
    if (!near || !far) die("can't connect");
    wl_registry_add_listener(wl_display_get_registry(near), &near_listener, NULL);
    wl_registry_add_listener(wl_display_get_registry(far), &far_listener, NULL);
    wl_display_roundtrip(near);
    wl_display_roundtrip(far);
    wl_display_roundtrip(far);                  // names of the screens
    if (!compositor || !subcompositor || !viewporter || !pixels || !near_dmabuf || !near_seat || !near_data || !shell) die("this is not anywin");
    if (!far_shm || !far_seat || !far_dmabuf || !sources || !copier || !mice || !keyboards || !far_data) die("this Hyprland is too old");

    far_pointer = wl_seat_get_pointer(far_seat);
    typist = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(keyboards, far_seat);
    int events = hypr_socket(".socket2.sock");
    if (events < 0) die("Hyprland does not answer");
    look_at_focused();
    check_finger();

    xdg_wm_base_add_listener(shell, &ping_listener, NULL);
    back = wl_compositor_create_surface(compositor);
    pic = wl_compositor_create_surface(compositor);
    pic_sub = wl_subcompositor_get_subsurface(subcompositor, pic, back);
    wl_subsurface_set_desync(pic_sub);
    struct wl_region *none = wl_compositor_create_region(compositor);
    wl_surface_set_input_region(pic, none);     // the window takes the mouse, bars included
    wl_region_destroy(none);
    back_view = wp_viewporter_get_viewport(viewporter, back);
    pic_view = wp_viewporter_get_viewport(viewporter, pic);

    pointer = wl_seat_get_pointer(near_seat);
    wl_pointer_add_listener(pointer, &pointer_listener, NULL);
    keys = wl_seat_get_keyboard(near_seat);
    wl_keyboard_add_listener(keys, &keyboard_listener, NULL);
    if (shapes) shape = wp_cursor_shape_manager_v1_get_pointer(shapes, pointer);
    near_device = wl_data_device_manager_get_data_device(near_data, near_seat);
    wl_data_device_add_listener(near_device, &near_device_listener, NULL);
    far_device = ext_data_control_manager_v1_get_data_device(far_data, far_seat);
    ext_data_control_device_v1_add_listener(far_device, &far_device_listener, NULL);

    struct xdg_surface *x = xdg_wm_base_get_xdg_surface(shell, back);
    xdg_surface_add_listener(x, &xdg_listener, NULL);
    top = xdg_surface_get_toplevel(x);
    xdg_toplevel_add_listener(top, &toplevel_listener, NULL);
    xdg_toplevel_set_app_id(top, "anywin-screen");
    xdg_toplevel_set_title(top, "Entire Screen");
    wl_surface_commit(back);
    copy_sound();
    hide_far_cursor();

    struct pollfd p[3] = {{wl_display_get_fd(near), POLLIN, 0}, {wl_display_get_fd(far), POLLIN, 0}, {events, POLLIN, 0}};
    for (;;) {
        if (wl_display_dispatch_pending(near) < 0 || wl_display_dispatch_pending(far) < 0) break;
        if (!cur && (!retry_at || (int32_t)(now_ms() - retry_at) >= 0)) { look_at_focused(); if (!cur) retry_at = (now_ms() + 500) | 1; }
        step();
        if ((wl_display_flush(near) < 0 && errno != EAGAIN) || (wl_display_flush(far) < 0 && errno != EAGAIN)) break;
        if (poll(p, 3, retry_at ? 100 : -1) < 0 && errno != EINTR) break;
        if (p[0].revents && wl_display_dispatch(near) < 0) break;
        if (p[1].revents && wl_display_dispatch(far) < 0) break;
        if (p[2].revents) on_events(events);
    }
    int code = 0;
    const struct wl_interface *what = NULL;
    struct wl_display *bad = wl_display_get_error(near) ? near : far;
    if (wl_display_get_error(bad) == EPROTO) code = wl_display_get_protocol_error(bad, &what, NULL);
    fprintf(stderr, "anywin-screen: lost %s: %s %s %d\n", bad == near ? "anywin" : "the desktop", strerror(wl_display_get_error(bad)), what ? what->name : "", code);
    return 1;
}
