// One window's pictures, encoded on the GPU in their own thread.
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct enc;
struct enc *enc_create(uint32_t win);
void enc_destroy(struct enc *e);
bool enc_ready(struct enc *e);          // can take another picture now
// Copies the pixels. w, h: the visible part; pw, ph: the picture with its padding. fmt: an AVPixelFormat.
// who: the viewer it is for. half: 4:2:0 colour, all that phones can decode.
void enc_submit(struct enc *e, int who, const uint8_t *px, int stride, int fmt, int w, int h, int pw, int ph, bool key, int bitrate, uint32_t input, bool half);
