/* CTR NF VR: the VR log, marks and crash recorder (docs/vr/logging.md).
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RUNTIME_VR_LOG_H
#define RUNTIME_VR_LOG_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Opens <port>\vr\logs\vr.log (the previous two kept as vr_prev.log, vr_prev2.log), writes the
 * session banner and arms the crash recorder. Call once, first thing in main. */
void runtime_vr_log_start(int argc, char **argv);
/* One line "[hh:mm:ss.mmm] [tag] text": tag is the text before the first ": ", lowercased,
 * unless given. Flushed on every line; also echoed to stderr (last_run.log) as "VR: ...". */
void runtime_vr_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void runtime_vr_logt(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* A decision and its reason (also "no"), with the numbers: the last five go with every mark. */
void runtime_vr_why(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The player's mark: one greppable "Mark N:" line with local time, uptime, game state and the
 * last decisions. source: what pressed it ("F8", "left stick click"). */
void runtime_vr_mark(const char *source);
/* What the game is doing, in words ("race on Crash Cove"), shown in marks and crash reports. */
void runtime_vr_set_state(const char *state);
/* True while a level other than the front end is loaded and running (races, battles, the
 * adventure hub): the game's own 3D world. False in the start screen and its menus (octane_*
 * levels, made for a flat screen) and while a level loads. */
int runtime_vr_in_game(void);
/* The game's own console output (src/runtime_file.c, fd 1 and 2): "LOADING LEVEL: '...'" and the
 * "level finished loading" line set the game state. */
void runtime_vr_game_output(const void *text, size_t size);

/* "Last mod activity" for the crash report: each VR hook stamps its slot when it runs. */
enum { VR_ACT_CAMERA, VR_ACT_FRAME, VR_ACT_XR_WAIT, VR_ACT_XR_END, VR_ACT_INPUT, VR_ACT_COUNT };
void runtime_vr_activity(int slot);

/* Called by the port's fatal exception report (src/probe.c) with the exception and a function
 * that names an address (module+offset or guest offset). Writes vr\logs\crash.txt without heap. */
typedef void (*VrDescribeAddress)(char *out, size_t size, uintptr_t address);
void runtime_vr_crash(void *exception_pointers, VrDescribeAddress describe);

#ifdef __cplusplus
}
#endif
#endif
