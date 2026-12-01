/* CTR NF VR, step 3 proof 1: alternate-eye stereo (docs/vr/step3-research.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_STEREO_H
#define RUNTIME_VR_STEREO_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Called once before the game starts (src/probe.c). With <port>\vr\vr.ini enabled=1 and the
 * expected code in place, every store of the main render camera's position moves it half the
 * eye separation to the left (even stores) and then to the right (odd stores). Never fatal. */
void runtime_vr_stereo_start(unsigned char *image, size_t size);
/* True when the hook is in. */
int runtime_vr_stereo_on(void);
/* Main camera stores so far (store n is drawn for the left eye when n is even), and the time stamp counter at the
 * newest one. */
uint32_t runtime_vr_stereo_stores(void);
uint64_t runtime_vr_stereo_store_tsc(void);
/* The main render camera (its address in guest memory), 0 before the first store. */
uint64_t runtime_vr_stereo_camera(void);
/* The offset is applied only while the headset session runs (gpu/shim/bbport_vr.cpp): before,
 * and once VR stops, the camera is the game's own (the stores are still counted). */
void runtime_vr_stereo_set_active(int on);
/* Half the eye separation in game units (vr.ini eye_separation / 2), and whether it is applied. */
float runtime_vr_stereo_half(void);
int runtime_vr_stereo_active(void);

#ifdef __cplusplus
}
#endif
#endif
