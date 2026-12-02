/* CTR NF VR: the kart the race camera follows, for the first-person seat camera (step 4b;
 * docs/vr/step4b-seat-camera.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_SEAT_H
#define RUNTIME_VR_SEAT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Called once before the game starts (src/probe.c): checks that the game functions the seat reads
 * the kart with are where USA 1.21 has them. Never fatal; without them there is no seat. */
void runtime_vr_seat_start(unsigned char *image, size_t size);

/* The kart the race camera follows, as the race camera itself finds it (CKartCamera update,
 * 0xc890c0), on the game's main thread. Only while the active gameplay camera is the race camera
 * (not the intro fly-over, the countdown or the end-of-race cameras).
 *   at: the kart's position (world, z up, game units);
 *   forward, up: the kart's own forward (+x) and up (+z) axes in the world, turned by the kart's
 *     rotation exactly as the race camera turns them (0xc89282, 0xc897c7).
 * Returns 1 with all three filled; 0 (nothing written) otherwise, with *why set to a short reason
 * when why is not NULL. */
int runtime_vr_seat_kart(float at[3], float forward[3], float up[3], const char **why);

/* The driver's head (the game's EBOLT_HEAD bolt point, from the animated skeleton) in the world,
 * for the driver the last successful runtime_vr_seat_kart found; call right after it, on the same
 * thread. Returns 1 with head filled; 0 otherwise, with *why set when why is not NULL. */
int runtime_vr_seat_head(float head[3], const char **why);

/* Which character drives (for per-character eye offsets): a short stable name for the driver the
 * last successful runtime_vr_seat_kart found, or NULL when it is not known (then the offsets of
 * "no character" are used). Main thread. */
const char *runtime_vr_seat_character(void);

/* Hides (want=1) or shows again (want=0) the followed driver's head with the game's own head
 * shrink, so the player does not see their driver's nose, teeth or hair from inside. Call on the
 * main thread after each runtime_vr_seat_kart; it asks the game once per driver and gives the head
 * back when the race camera stops (intro, countdown, finish) or want is 0. Returns 1 while the
 * head is hidden. */
int runtime_vr_seat_hide_head(int want);

/* Hides (want=1) or shows again the followed driver from the player's camera only (its shadow
 * stays): sets `bits` in the driver model instance's _forceViewportDisableFlags. Same call pattern
 * as runtime_vr_seat_hide_head. Returns 1 while hidden. */
int runtime_vr_seat_hide_driver(int want, unsigned bits);

/* The race camera (CKartCamera) while it is the active gameplay camera, else NULL. Main thread. */
void *runtime_vr_seat_race_camera(void);

#ifdef __cplusplus
}
#endif
#endif
