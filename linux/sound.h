// Plays the sound of a server's apps, with just enough buffer for the network.
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct Sound Sound;
Sound *sound_new(void);
void sound_reset(Sound *s);                             // a new connection counts from another number
void sound_got(Sound *s, const uint8_t *d, size_t n);   // on the link's thread
double sound_delay(Sound *s);                           // ms from here to the ear; 0 while silent
