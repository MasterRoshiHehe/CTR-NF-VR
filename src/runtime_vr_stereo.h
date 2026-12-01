/* CTR NF VR: the main render camera hook (step 3 proof 1 stereo, step 4a head tracking;
 * docs/vr/step4a-head-tracking.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_STEREO_H
#define RUNTIME_VR_STEREO_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* The camera hook is called with the Windows x64 convention (the host's on Windows; ms_abi in the
 * Linux test harness). */
#if defined(_WIN32)
#define VR_CAMERA_ABI
#else
#define VR_CAMERA_ABI __attribute__((ms_abi))
#endif
/* Called on the game's main thread right after it stored the main render camera's view matrix
 * (camera + 0x70, world to camera, row vectors) and just after it built its projection (camera +
 * 0xb0). May rewrite both. store: the main camera stores so far, this one included. */
typedef void (VR_CAMERA_ABI *RuntimeVrCameraHook)(float *camera, uint32_t store);

/* Called once before the game starts (src/probe.c). With <port>\vr\vr.ini enabled=1 and the
 * expected code in place, every main camera store is counted and goes through the hook set with
 * runtime_vr_stereo_set_hook. Never fatal. */
void runtime_vr_stereo_start(unsigned char *image, size_t size);
/* True when the hook site is patched. */
int runtime_vr_stereo_on(void);
/* The hook the stores go through (NULL: the game's own camera, stores still counted). */
void runtime_vr_stereo_set_hook(RuntimeVrCameraHook hook);
/* Main camera stores so far, and the time stamp counter at the newest one. */
uint32_t runtime_vr_stereo_stores(void);
uint64_t runtime_vr_stereo_store_tsc(void);
/* The main render camera (its address in guest memory), 0 before the first store. */
uint64_t runtime_vr_stereo_camera(void);

#ifdef __cplusplus
}
#endif
#endif
