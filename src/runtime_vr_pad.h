/* CTR NF VR: the headset's controllers as player 1's controller (gpu/shim/bbport_vr.cpp reads
 * them through OpenXR; src/runtime_pad.c merges them into port 1 with the keyboard and gamepad).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_PAD_H
#define RUNTIME_VR_PAD_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Buttons as scePadReadState gives them (src/runtime_pad.c BTN_*). */
enum {
    VR_PAD_L3 = 0x2, VR_PAD_R3 = 0x4, VR_PAD_OPTIONS = 0x8,
    VR_PAD_L2 = 0x100, VR_PAD_R2 = 0x200, VR_PAD_L1 = 0x400, VR_PAD_R1 = 0x800,
    VR_PAD_TRIANGLE = 0x1000, VR_PAD_CIRCLE = 0x2000, VR_PAD_CROSS = 0x4000, VR_PAD_SQUARE = 0x8000,
};
typedef struct {
    uint32_t buttons;
    uint8_t left_x, left_y, right_x, right_y; /* 0..255, 128 centred, y down as on a PS4 pad */
    uint8_t l2, r2;                           /* 0..255 */
} RuntimeVrPad;
/* Fills *out and returns 1 while the controllers are live, else 0 (nothing merged). Called on the
 * game's threads, at every controller read; must not block. */
typedef int (*RuntimeVrPadSource)(RuntimeVrPad *out);
void runtime_pad_set_vr_source(RuntimeVrPadSource source);

#ifdef __cplusplus
}
#endif
#endif
