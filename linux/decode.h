// Pictures from a server to textures for GTK, on the graphics card where it can.
#pragma once
#include "link.h"
#include <gdk/gdk.h>
typedef struct Decoder Decoder;
bool decoder_wants_half(void);      // true if the card decodes HEVC but only with 4:2:0 colour
Decoder *decoder_new(void);
void decoder_free(Decoder *d);
GdkTexture *decoder_run(Decoder *d, struct picture *p);         // NULL: ask for a whole picture
GdkTexture *popup_texture(struct picture *p);
