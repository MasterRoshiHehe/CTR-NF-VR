/* CTR NF VR: a square eye picture (docs/vr/eye-square.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_SHAPE_H
#define RUNTIME_VR_SHAPE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Called once before the game starts (src/probe.c), after the game's patches are applied and
 * after runtime_vr_stereo_start. With VR on, vr.ini eye_square=N (N pixels, 1440..2880) and the
 * game on Internal resolution 2160 (the render scale patch reads 2.0), the game's display buffer
 * becomes N x N and its 3D targets N x N too (each axis scaled on its own), instead of
 * 3840 x 2160. Never fatal: anything unexpected leaves the game as it was, with a log line. */
void runtime_vr_shape_start(unsigned char *image, size_t size);
/* The side of the square eye picture when it is in place, else 0 (16:9 as before). */
uint32_t runtime_vr_shape_side(void);

#ifdef __cplusplus
}
#endif
#endif
