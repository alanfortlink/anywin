// What the windows (main.c), the servers (computer.c) and the launcher (launcher.c) share. All on the main thread.
#pragma once
#include "link.h"
#include "sound.h"
#include <gtk/gtk.h>

#define SCREEN_APP "anywin-screen"

struct app { char *id, *name, *words, *icon; GdkTexture *tex; };
struct info { uint32_t id; char *app, *title; bool away; };         // a window there; away: on another device now
struct computer {
    uint32_t index;                 // window ids here are index << 24 | the server's id
    char *spec, *name, *dir;        // spec: a host from ~/.ssh/config, or a pairing code
    bool mac, up, taken;
    Link *link;
    Sound *sound;
    GHashTable *known, *seen;       // id: struct info, without dialogs; and ids listed since connecting
    GPtrArray *apps, *wanted;       // struct app; what to open once connected
    uint32_t sum;
};
extern GPtrArray *computers;
extern GtkApplication *gtk;

// computer.c
struct computer *computer_add(const char *spec, uint64_t device);
struct computer *computer_of(uint32_t id);
void computer_remove(struct computer *c);
void computer_named(struct computer *c, const char *os, const char *name);
bool computer_find(struct computer *c, bool fresh, char addr[64], int *port, uint64_t *token);      // any thread; can take seconds
void computer_ask_apps(struct computer *c);
void computer_got_apps(struct computer *c, const uint8_t *d, size_t n);
GPtrArray *computer_windows(struct computer *c, const char *app);   // struct info, not owned
const struct app *computer_app(struct computer *c, const char *id);
char **computers_saved(void);
void computers_save(void);
bool computer_here(char addr[64], int *port, uint64_t *token);      // the server on this computer, if there is one
char *computers_code(GPtrArray *list);                              // one pairing code for all of them and this one; not on the main thread
char *config_path(const char *name);

// main.c
void open_app(struct computer *c, char type, const char *app);      // 'O', or 'N' for a new window
void show_window(uint32_t id);
bool is_shown(uint32_t id);
void add_computers(const char *text);
void close_windows_of(struct computer *c);
void linked(struct computer *c, bool up);
void message(struct computer *c, uint8_t type, const uint8_t *d, size_t n);
void arrived(struct computer *c, struct picture *p);                // on the link's thread
void maybe_quit(void);

// launcher.c
void launcher_show(void);
void launcher_changed(void);
void launcher_say(const char *text);
bool launcher_visible(void);
char *launcher_dump(void);          // for tests
void launcher_key(const char *what);
