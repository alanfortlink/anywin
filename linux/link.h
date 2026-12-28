// UDP link to a server: reliable messages, and pictures with loss repair. One thread for each.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct picture {
    uint32_t win, input;
    uint8_t type;
    bool key;
    int w, h, pw, ph;               // visible part, and the whole picture with its padding
    uint8_t *d;                     // with room after it for a decoder that reads too far
    size_t n;
};
void picture_free(struct picture *p);

// All called on the link's thread.
struct link_handler {
    void (*up)(void *me);
    void (*down)(void *me);         // lost; it keeps trying
    void (*taken)(void *me);        // the same device connected again elsewhere; it stops
    void (*message)(void *me, uint8_t type, const uint8_t *d, size_t n);
    void (*picture)(void *me, struct picture *p);       // yours to free
    void (*sound)(void *me, const uint8_t *d, size_t n);
    bool (*find)(void *me, bool fresh, char addr[64], int *port, uint64_t *token);
};
typedef struct Link Link;
Link *link_new(const struct link_handler *h, void *me, uint64_t device);
void link_start(Link *l);
void link_stop(Link *l);
void link_send(Link *l, char type, const void *d, size_t n);
int link_rtt(Link *l);
double now_ms(void);
