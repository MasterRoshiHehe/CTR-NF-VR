/* CTR NF VR: the driver's own arms, hands and fingers follow the VR controllers (step 10a;
 * docs/vr/step10a-hands.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_HANDS_H
#define RUNTIME_VR_HANDS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* One controller: its grip pose in the headset's LOCAL space (metres; the space the head views
 * are located in), and how far each finger group is curled (0 open .. 1 closed). */
typedef struct RuntimeVrHand {
    int valid;        /* the grip pose is tracked */
    float pos[3];     /* metres */
    float rot[9];     /* column-vector rotation, row-major: rot[r*3+c]; column c = grip axis c */
    float index;      /* trigger */
    float thumb;      /* touching or pressing A/B (X/Y), the stick or the thumb rest */
    float fingers;    /* grip: middle, ring and little finger */
} RuntimeVrHand;

/* Settings (live). */
typedef struct RuntimeVrHandsSettings {
    int arms;          /* the arms and hands follow the controllers */
    int fingers;       /* the fingers follow the buttons */
    float pitch;       /* degrees the hand is turned up (+) / down (-) at the wrist from the grip */
    float forward;     /* game units the hand is moved forward (+) / back along the controller */
    float up;          /* game units the hand is moved up (+) / down along the controller */
} RuntimeVrHandsSettings;

/* Called once before the game starts (src/probe.c): checks the game's bone code (USA 1.21) and
 * puts the hook on it. Never fatal; without it the arms stay the game's. */
void runtime_vr_hands_start(unsigned char *image, size_t size);

/* VR thread, once per headset frame: both controllers (0 left, 1 right). */
void runtime_vr_hands_set_input(const RuntimeVrHand hands[2]);

/* Game thread: the settings. */
void runtime_vr_hands_set_settings(const RuntimeVrHandsSettings *settings);

/* Game thread, at each seat camera store (bbport_vr.cpp ApplySeat), right after
 * runtime_vr_seat_kart: where the headset's LOCAL space sits in the world this frame (its origin
 * `origin`, its x, y, z axes `right`, `up`, `back`, unit vectors, z up world; `scale` game units per
 * metre) and the driver's model (runtime_vr_seat_driver_model; NULL: no hands now). */
void runtime_vr_hands_set_seat(void *driver_model, const float origin[3], const float right[3],
                               const float up[3], const float back[3], float scale);

/* What the hands do now, one short line (the debug menu). */
void runtime_vr_hands_status(char *out, size_t size);

#ifdef __cplusplus
}
#endif
#endif
