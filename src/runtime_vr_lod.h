/* CTR NF VR: the shader detail distance (far detail in VR; docs/vr/step4a-head-tracking.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_LOD_H
#define RUNTIME_VR_LOD_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Called once before the game starts (src/probe.c), after runtime_vr_stereo_start: with the
 * camera hook in (VR enabled, USA 1.21) and the expected code in place, every scene pass's shader
 * detail distance goes through the scale set with runtime_vr_lod_set_scale. Never fatal. */
void runtime_vr_lod_start(unsigned char *image, size_t size);
/* True when the site is patched. */
int runtime_vr_lod_on(void);
/* The factor positive shader detail distances are multiplied by (1: the game's own). */
void runtime_vr_lod_set_scale(float scale);
/* The newest distance the game set (before the scale; -1 or 0 when a pass has none) and how many
 * times one was set. */
float runtime_vr_lod_seen(void);
uint32_t runtime_vr_lod_count(void);

#ifdef __cplusplus
}
#endif
#endif
