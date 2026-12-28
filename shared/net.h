// UDP link to the viewers. Each has a number from 0 to VIEWERS - 1; -1 is nobody.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FRAG 1180
#define VIEWERS 6

typedef struct { uint8_t *p; size_t len, cap; } Buf;
void buf_add(Buf *b, const void *d, size_t n);
static inline void buf8(Buf *b, uint8_t v) { buf_add(b, &v, 1); }
static inline void buf16(Buf *b, uint16_t v) { buf_add(b, &v, 2); }
static inline void buf32(Buf *b, uint32_t v) { buf_add(b, &v, 4); }
void buf_str(Buf *b, const char *s);        // u32 length, then bytes

struct net_handler {
    void (*connected)(int who);             // a viewer (re)connected: send it everything
    void (*disconnected)(int who);
    void (*message)(int who, uint8_t type, const uint8_t *p, size_t n);
};

int net_start(const char *addr, int port, uint64_t token, const struct net_handler *h);  // returns the socket
void net_readable(void);                    // main thread, when the socket is readable
void net_tick(void);                        // main thread, every few ms
void net_send(int who, uint8_t type, Buf *b);           // reliable and in order; empties b
void net_frame(int who, uint32_t win, uint32_t frame, const uint8_t *d, size_t n);   // any thread
void net_audio(int who, const uint8_t *d, size_t n);    // any thread; sent at once, ahead of pictures
bool net_up(int who);
uint64_t net_device(int who);               // stays the same when that viewer connects again
int net_backlog_ms(int who);                // how long the queued pictures take to send
int net_rate(int who);                      // bits a second the link seems to carry
bool net_tailscale_address(char *out, size_t cap);
bool net_key(uint64_t *key);
uint32_t now_ms(void);
uint64_t now_us(void);
