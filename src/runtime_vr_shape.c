/* CTR NF VR: a square eye picture (docs/vr/eye-square.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The headset's eye is about as tall as it is wide (Quest 3 through Virtual Desktop: about 102 x
 * 104 degrees, the runtime asks for 2764 x 2940 pixels), but the game draws 16:9. At Internal
 * resolution 2160 that is 3840 x 2160: plenty across, too few rows down. The same 8.3 million
 * pixels as 2880 x 2880 give each eye a third more rows, so the picture is sharper up and down for
 * the same GPU work and memory.
 *
 * How the game sizes its pictures (USA 1.21 image offsets; docs/sacredfire/13-resolution.md):
 * - The display setup, on the PS4 Pro path, doubles the output size into the display buffer's
 *   size (0x13aa648..0x13aa662: add ecx,ecx; mov [r14+0x540],ecx; mov r8d,[r14+0x544];
 *   add r8d,r8d; mov [r14+0x544],r8d) and passes ecx/r8d on to the call that makes the buffer.
 *   Those 26 bytes become: mov ecx,N; mov [r14+0x540],ecx; mov r8d,N; mov [r14+0x544],r8d; nop.
 *   The output size in the settings stays 1920x1080, so menus, the HUD and the 3D camera are still
 *   laid out for 16:9 and only stretched into the square buffer; the headset's flat screen shows it
 *   at 16:9 again, and in races the projection comes from the headset's field of view anyway.
 * - The 3D targets are the authored 1920x1080 sizes times the render scale getter 0x13e2eb0
 *   (f * [this+0x548], 2.0 at Internal resolution 2160). Its four callers (0x248f6b, 0x32fdd8,
 *   0x330875, 0xc8d27c) each call it twice, first for x and then for y (checked: the first result
 *   multiplies the width the vcall +0x210 returns through rsi, the second the height through rdx).
 *   The first calls go to a few instructions that call the getter and multiply by N/3840, the
 *   second ones to the same with N/2160.
 * Every site is checked byte for byte before anything is written; if one differs nothing is
 * written. N is at most 2880 so the targets never take more memory than at 3840 x 2160, which the
 * larger GPU heap of Internal resolution 2160 is made for. */
#include "runtime_vr_shape.h"
#include "runtime_vr_log.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define SCALE_SITE 0x13aa662   /* the render scale load, `mov eax,imm32` once patched */
#define DISPLAY_SITE 0x13aa648 /* the Pro path's output doubling, 26 bytes */
#define DISPLAY_LEN 26
#define GETTER 0x13e2eb0
#define SIDE_DEFAULT 0u /* off unless vr.ini asks */
#define SIDE_MIN 1440u
#define SIDE_MAX 2880u

static const uint32_t x_calls[4] = {0x248f6b, 0x32fdd8, 0x330875, 0xc8d27c};
static const uint32_t y_calls[4] = {0x248f80, 0x32fdf2, 0x33088f, 0xc8d294};

static volatile uint32_t active_side;

uint32_t runtime_vr_shape_side(void) { return active_side; }

#ifdef _WIN32
/* <port>\vr\vr.ini: eye_square (pixels; 0 = off). Missing: the default. */
static uint32_t read_side(void) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return SIDE_DEFAULT;
    for (int up = 0; up < 2; ++up) {
        wchar_t *slash = wcsrchr(path, L'\\');
        if (slash) *slash = 0;
    }
    if (wcslen(path) + 16 >= MAX_PATH) return SIDE_DEFAULT;
    wcscat(path, L"\\vr\\vr.ini");
    FILE *f = _wfopen(path, L"r");
    if (!f) return SIDE_DEFAULT;
    uint32_t side = SIDE_DEFAULT;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (isspace((unsigned char)*p)) ++p;
        if (*p == '#' || *p == ';' || *p == '[') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *key_end = eq;
        while (key_end > p && isspace((unsigned char)key_end[-1])) --key_end;
        *key_end = 0;
        for (char *c = p; *c; ++c) *c = (char)tolower((unsigned char)*c);
        if (!strcmp(p, "eye_square")) {
            side = (uint32_t)strtoul(eq + 1, NULL, 10);
            if (side == 1) side = 2880; /* the debug menu's toggle */
        }
    }
    fclose(f);
    return side;
}

/* A page within rel32 reach of every site (they span 0x248f6b..0x13aa662, about 18 MB). */
static unsigned char *near_page(unsigned char *image) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const uintptr_t step = info.dwAllocationGranularity;
    unsigned char *mid = image + GETTER;
    const uintptr_t base = (uintptr_t)mid & ~(step - 1);
    for (uintptr_t k = 1; k < 0x6000; ++k) {
        for (int dir = -1; dir <= 1; dir += 2) {
            const uintptr_t want = dir < 0 ? base - k * step : base + k * step;
            if (dir < 0 && want > base) continue;
            unsigned char *p = VirtualAlloc((void *)want, 4096, MEM_RESERVE | MEM_COMMIT,
                                            PAGE_READWRITE); /* execute-read once written */
            if (!p) continue;
            const int64_t lo = (int64_t)(uintptr_t)p - (int64_t)(uintptr_t)(image + x_calls[0]);
            const int64_t hi = (int64_t)(uintptr_t)p - (int64_t)(uintptr_t)(image + DISPLAY_SITE);
            if (lo > -0x70000000LL && lo < 0x70000000LL && hi > -0x70000000LL && hi < 0x70000000LL)
                return p;
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return NULL;
}

/* The cave's code page goes from read-write to execute-read (never writable and executable at once). */
static int seal_code(unsigned char *cave) {
    DWORD old;
    if (!VirtualProtect(cave, 0x1000, PAGE_EXECUTE_READ, &old)) return 0;
    FlushInstructionCache(GetCurrentProcess(), cave, 0x1000);
    return 1;
}

static unsigned char *put(unsigned char *p, const void *bytes, size_t n) {
    memcpy(p, bytes, n);
    return p + n;
}

/* rel32 at p (the instruction ends at p + 4 + tail) to target. */
static unsigned char *rel(unsigned char *p, const void *target, int tail) {
    const int32_t d = (int32_t)((intptr_t)target - (intptr_t)(p + 4 + tail));
    memcpy(p, &d, 4);
    return p + 4;
}

static int calls_getter(const unsigned char *image, uint32_t at) {
    if (image[at] != 0xe8) return 0;
    int32_t d;
    memcpy(&d, image + at + 1, 4);
    return (int64_t)at + 5 + d == GETTER;
}

/* sub rsp,8 (the getter is entered with the stack as from a call); call getter; add rsp,8;
 * vmulss xmm0,xmm0,[rip+factor]; ret. Only xmm0, the getter's result, and the flags change. */
static unsigned char *scaled_getter(unsigned char *p, unsigned char *getter, const float *factor) {
    p = put(p, "\x48\x83\xec\x08", 4);
    p = put(p, "\xe8", 1); p = rel(p, getter, 0);
    p = put(p, "\x48\x83\xc4\x08", 4);
    p = put(p, "\xc5\xfa\x59\x05", 4); p = rel(p, factor, 0);
    p = put(p, "\xc3", 1);
    return p;
}

static int retarget(unsigned char *image, uint32_t at, unsigned char *to) {
    DWORD old;
    if (!VirtualProtect(image + at, 5, PAGE_EXECUTE_READWRITE, &old)) return 0;
    rel(image + at + 1, to, 0);
    VirtualProtect(image + at, 5, old, &old);
    return 1;
}

void runtime_vr_shape_start(unsigned char *image, size_t size) {
    const uint32_t side = read_side();
    if (side == 0) {
        runtime_vr_logt("shape", "Eye picture 16:9 (vr.ini eye_square=0)");
        return;
    }
    if (side < SIDE_MIN || side > SIDE_MAX || side % 8) {
        runtime_vr_logt("shape", "Eye picture 16:9: eye_square=%u is not a multiple of 8 from %u "
                        "to %u", side, SIDE_MIN, SIDE_MAX);
        return;
    }
    if (size < DISPLAY_SITE + 0x10000) {
        runtime_vr_logt("shape", "Eye picture 16:9: the game image is too small");
        return;
    }
    /* Internal resolution 2160: the render plan's `mov eax,2.0` (and the larger GPU heap). */
    static const unsigned char scale_2160[5] = {0xb8, 0x00, 0x00, 0x00, 0x40};
    if (memcmp(image + SCALE_SITE, scale_2160, sizeof scale_2160)) {
        runtime_vr_logt("shape", "Eye picture 16:9: the square picture needs Internal resolution "
                        "2160 (bytes at %#x: %02x %02x %02x %02x %02x)", SCALE_SITE,
                        image[SCALE_SITE], image[SCALE_SITE + 1], image[SCALE_SITE + 2],
                        image[SCALE_SITE + 3], image[SCALE_SITE + 4]);
        return;
    }
    static const unsigned char doubling[DISPLAY_LEN] = {
        0x01, 0xc9,                                     /* add ecx,ecx */
        0x41, 0x89, 0x8e, 0x40, 0x05, 0x00, 0x00,       /* mov [r14+0x540],ecx */
        0x45, 0x8b, 0x86, 0x44, 0x05, 0x00, 0x00,       /* mov r8d,[r14+0x544] */
        0x45, 0x01, 0xc0,                               /* add r8d,r8d */
        0x45, 0x89, 0x86, 0x44, 0x05, 0x00, 0x00};      /* mov [r14+0x544],r8d */
    unsigned char single[DISPLAY_LEN]; /* the same with the doubling removed (480 and 720) */
    memcpy(single, doubling, sizeof single);
    memset(single, 0x90, 2);
    memset(single + 16, 0x90, 3);
    if (memcmp(image + DISPLAY_SITE, doubling, DISPLAY_LEN) &&
        memcmp(image + DISPLAY_SITE, single, DISPLAY_LEN)) {
        runtime_vr_logt("shape", "Eye picture 16:9: unexpected code at %#x (not USA 1.21, or "
                        "another patch there)", DISPLAY_SITE);
        return;
    }
    static const unsigned char getter_start[9] = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50,
                                                  0x48, 0x89, 0xfb};
    if (memcmp(image + GETTER, getter_start, sizeof getter_start)) {
        runtime_vr_logt("shape", "Eye picture 16:9: unexpected code at the render scale getter %#x",
                        GETTER);
        return;
    }
    for (int i = 0; i < 4; ++i) {
        if (!calls_getter(image, x_calls[i]) || !calls_getter(image, y_calls[i])) {
            runtime_vr_logt("shape", "Eye picture 16:9: %#x/%#x do not call the render scale "
                            "getter", x_calls[i], y_calls[i]);
            return;
        }
    }
    unsigned char *cave = near_page(image);
    if (!cave) {
        runtime_vr_logt("shape", "Eye picture 16:9: no memory within reach of the game's code");
        return;
    }
    float *factor = (float *)(cave + 0x100);
    factor[0] = (float)side / 3840.0f; /* the getter returns f * 2.0 for 1920 or 1080 */
    factor[1] = (float)side / 2160.0f;
    unsigned char *cave_x = cave, *cave_y = cave + 0x40;
    if (scaled_getter(cave_x, image + GETTER, &factor[0]) > cave_y ||
        scaled_getter(cave_y, image + GETTER, &factor[1]) > cave + 0x100) {
        runtime_vr_logt("shape", "Eye picture 16:9: code too long");
        return;
    }
    if (!seal_code(cave)) { /* the factors above stay readable */
        runtime_vr_logt("shape", "Eye picture 16:9: the scale code could not be made execute-read");
        return;
    }

    unsigned char display[DISPLAY_LEN];
    unsigned char *p = display;
    p = put(p, "\xb9", 1); memcpy(p, &side, 4); p += 4;              /* mov ecx,N */
    p = put(p, "\x41\x89\x8e\x40\x05\x00\x00", 7);                   /* mov [r14+0x540],ecx */
    p = put(p, "\x41\xb8", 2); memcpy(p, &side, 4); p += 4;          /* mov r8d,N */
    p = put(p, "\x45\x89\x86\x44\x05\x00\x00", 7);                   /* mov [r14+0x544],r8d */
    p = put(p, "\x90", 1);
    if (p != display + DISPLAY_LEN) {
        runtime_vr_logt("shape", "Eye picture 16:9: display patch has the wrong length");
        return;
    }
    DWORD old;
    if (!VirtualProtect(image + DISPLAY_SITE, DISPLAY_LEN, PAGE_EXECUTE_READWRITE, &old)) {
        runtime_vr_logt("shape", "Eye picture 16:9: %#x could not be patched", DISPLAY_SITE);
        return;
    }
    memcpy(image + DISPLAY_SITE, display, DISPLAY_LEN);
    VirtualProtect(image + DISPLAY_SITE, DISPLAY_LEN, old, &old);
    int retargeted = 0;
    for (int i = 0; i < 4; ++i) {
        retargeted += retarget(image, x_calls[i], cave_x);
        retargeted += retarget(image, y_calls[i], cave_y);
    }
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    if (retargeted != 8) {
        /* Cannot happen once the display site was writable; say so if it does. */
        runtime_vr_logt("shape", "Eye picture: only %d of 8 scale calls could be patched", retargeted);
    }
    active_side = side;
    runtime_vr_logt("shape", "Square eye picture: display buffer and 3D targets %ux%u (3840x2160 "
                    "scaled by %.4f across and %.4f down), same pixel count; menus stay 16:9 on the "
                    "flat screen", side, side, factor[0], factor[1]);
}
#else
void runtime_vr_shape_start(unsigned char *image, size_t size) { (void)image; (void)size; }
#endif
