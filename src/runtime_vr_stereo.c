/* CTR NF VR, step 3 proof 1: alternate-eye stereo (docs/vr/step3-research.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The render camera's position is written once per pass and frame by
 *   0xaf7326  vmovups [rbx+0xa0], xmm3      (USA 1.21; rbx the camera, r15 the pass)
 * Camera +0x70.. is its view matrix (_viewMatrix, world to camera, row vectors: v_cam = v_world *
 * M), +0xb0.. its projection (built by 0x148f730 just before: m23 = -1, so the camera looks down
 * -z, +x is right on screen, +y up; the world is z-up). So +0xa0 is the view translation, in camera
 * space: adding (+h, 0, 0) to it moves everything h to the right in the picture, which is the
 * camera moving h to the left. (cloud.8 added a multiple of the row at +0x80 instead: that row is
 * the world's y axis seen from the camera, so the eyes were apart along world y, which is sideways
 * only when the camera looks along world x. Found from the cloud.8 log, 2026-12-01.)
 * Reflection passes branch away before the store (0xaf72b8, _isReflectionPass +0x150). The
 * store jumps to a few instructions next to the image that, for the pass named "main"
 * (CPreRenderUpdatePass::_cameraName +0x138), count the store, stamp it with the time stamp
 * counter, keep the camera's address, and add (+half, 0, 0) when the store's number is even (the
 * left eye) and (-half, 0, 0) when odd (the right eye). The presenter tags each flipped frame
 * with the parity of the stores counted at its flip (gpu/shim/bbport_vr.cpp), so every frame
 * goes to the eye it was drawn for. Registers: rax and rcx are written again before they are
 * read after the store (0xaf733b, 0xaf733f), as is xmm1 (0xaf732e) and the flags (0xaf7358);
 * rdx is live and kept. */
#include "runtime_vr_stereo.h"
#include "runtime_vr_log.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define STORE_SITE 0xaf7326
#define FOV_SITE 0xaf7278 /* vmulss xmm0,xmm0,[rip+57.29578]: the same function, checked too */

/* The cave's data, at cave + DATA. */
struct stereo_data {
    volatile uint32_t count;
    uint32_t unused;
    volatile uint64_t tsc;
    volatile uint64_t camera;
    uint64_t save_rdx;
    float plus[4];  /* +half, 0, 0, 0: the left eye (camera half to the left) */
    float minus[4]; /* -half, 0, 0, 0: the right eye */
};
#define DATA 0x100

static struct stereo_data *data;
static float half_setting; /* vr.ini eye_separation / 2 */
static volatile int applied;

int runtime_vr_stereo_on(void) { return data != NULL; }
uint32_t runtime_vr_stereo_stores(void) { return data ? data->count : 0; }
uint64_t runtime_vr_stereo_store_tsc(void) { return data ? data->tsc : 0; }
uint64_t runtime_vr_stereo_camera(void) { return data ? data->camera : 0; }
float runtime_vr_stereo_half(void) { return half_setting; }
int runtime_vr_stereo_active(void) { return applied; }

void runtime_vr_stereo_set_active(int on) {
    if (!data || applied == !!on) return;
    applied = !!on;
    const float half = on ? half_setting : 0.0f;
    /* Aligned 4-byte writes: the game thread reads whole floats. */
    data->plus[0] = half;
    data->minus[0] = -half;
    runtime_vr_logt("stereo", "Stereo %s (half separation %.2f game units)", on ? "on" : "off", half);
}

#ifdef _WIN32
/* <port>\vr\vr.ini (the folder above bin\): enabled, eye_separation. */
static int read_settings(float *separation) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    for (int up = 0; up < 2; ++up) {
        wchar_t *slash = wcsrchr(path, L'\\');
        if (slash) *slash = 0;
    }
    if (wcslen(path) + 16 >= MAX_PATH) return 0;
    wcscat(path, L"\\vr\\vr.ini");
    FILE *f = _wfopen(path, L"r");
    if (!f) return 0;
    int enabled = 0;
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
        char *value = eq + 1;
        while (isspace((unsigned char)*value)) ++value;
        if (!strcmp(p, "enabled"))
            enabled = value[0] == '1' || !strncmp(value, "true", 4) || !strncmp(value, "yes", 3);
        else if (!strcmp(p, "eye_separation")) {
            const float v = strtof(value, NULL);
            if (v >= 0.0f && v <= 100.0f) *separation = v;
        }
    }
    fclose(f);
    return enabled;
}

/* A page within rel32 reach of the site. */
static unsigned char *near_page(unsigned char *site) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const uintptr_t step = info.dwAllocationGranularity;
    const uintptr_t base = (uintptr_t)site & ~(step - 1);
    for (uintptr_t k = 1; k < 0x6000; ++k) {
        for (int dir = -1; dir <= 1; dir += 2) {
            const uintptr_t want = dir < 0 ? base - k * step : base + k * step;
            if (dir < 0 && want > base) continue;
            unsigned char *p = VirtualAlloc((void *)want, 4096, MEM_RESERVE | MEM_COMMIT,
                                            PAGE_EXECUTE_READWRITE);
            if (!p) continue;
            const int64_t d = (int64_t)(uintptr_t)p - (int64_t)(uintptr_t)site;
            if (d > -0x70000000LL && d < 0x70000000LL) return p;
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return NULL;
}

static unsigned char *put(unsigned char *p, const void *bytes, size_t n) {
    memcpy(p, bytes, n);
    return p + n;
}

/* rip-relative disp32 at p (the instruction ends at p + 4 + tail) to target. */
static unsigned char *rel(unsigned char *p, const void *target, int tail) {
    const int32_t d = (int32_t)((intptr_t)target - (intptr_t)(p + 4 + tail));
    memcpy(p, &d, 4);
    return p + 4;
}

void runtime_vr_stereo_start(unsigned char *image, size_t size) {
    static const unsigned char store[8] = {0xc5, 0xf8, 0x11, 0x9b, 0xa0, 0x00, 0x00, 0x00};
    /* the two row stores before it: vmovups [rbx+0x80],xmm1; vmovups [rbx+0x90],xmm2 */
    static const unsigned char rows[16] = {0xc5, 0xf8, 0x11, 0x8b, 0x80, 0x00, 0x00, 0x00,
                                           0xc5, 0xf8, 0x11, 0x93, 0x90, 0x00, 0x00, 0x00};
    static const unsigned char fov[4] = {0xc5, 0xfa, 0x59, 0x05};
    float separation = 6.4f;
    if (!read_settings(&separation)) return; /* VR off: nothing to say beyond the xr log */
    if (size < STORE_SITE + 16 || memcmp(image + STORE_SITE, store, sizeof store) ||
        memcmp(image + STORE_SITE - 16, rows, sizeof rows) || memcmp(image + FOV_SITE, fov, sizeof fov)) {
        runtime_vr_logt("stereo", "Stereo off: unexpected code at the camera store %#x (not USA 1.21, "
                        "or another patch there)", STORE_SITE);
        return;
    }
    unsigned char *site = image + STORE_SITE;
    unsigned char *cave = near_page(site);
    if (!cave) {
        runtime_vr_logt("stereo", "Stereo off: no memory within reach of the camera store");
        return;
    }
    struct stereo_data *d = (struct stereo_data *)(cave + DATA);
    memset(d, 0, sizeof *d);
    unsigned char *p = cave, *jz, *jne1, *jne2, *jnz_odd, *jmp_add, *odd, *add, *plain;
    p = put(p, "\x49\x8b\x87\x38\x01\x00\x00", 7); /* mov rax,[r15+0x138] (_cameraName) */
    p = put(p, "\x48\x85\xc0", 3);                 /* test rax,rax */
    p = put(p, "\x74\x00", 2); jz = p - 1;         /* jz plain */
    p = put(p, "\x81\x38\x6d\x61\x69\x6e", 6);     /* cmp dword [rax],"main" */
    p = put(p, "\x75\x00", 2); jne1 = p - 1;       /* jne plain */
    p = put(p, "\x80\x78\x04\x00", 4);             /* cmp byte [rax+4],0 */
    p = put(p, "\x75\x00", 2); jne2 = p - 1;       /* jne plain */
    p = put(p, "\x48\x89\x1d", 3); p = rel(p, (void *)&d->camera, 0);   /* mov [camera],rbx */
    p = put(p, "\x48\x89\x15", 3); p = rel(p, &d->save_rdx, 0);         /* mov [save_rdx],rdx */
    p = put(p, "\x0f\x31", 2);                                          /* rdtsc */
    p = put(p, "\x48\xc1\xe2\x20", 4);                                  /* shl rdx,32 */
    p = put(p, "\x48\x09\xd0", 3);                                      /* or rax,rdx */
    p = put(p, "\x48\x89\x05", 3); p = rel(p, (void *)&d->tsc, 0);      /* mov [tsc],rax */
    p = put(p, "\x48\x8b\x15", 3); p = rel(p, &d->save_rdx, 0);         /* mov rdx,[save_rdx] */
    p = put(p, "\x8b\x05", 2); p = rel(p, (void *)&d->count, 0);        /* mov eax,[count] */
    p = put(p, "\xff\xc0", 2);                                          /* inc eax */
    p = put(p, "\x89\x05", 2); p = rel(p, (void *)&d->count, 0);        /* mov [count],eax */
    p = put(p, "\xa8\x01", 2);                                          /* test al,1 */
    p = put(p, "\x75\x00", 2); jnz_odd = p - 1;                         /* jnz odd */
    p = put(p, "\xc5\xf8\x10\x0d", 4); p = rel(p, d->plus, 0);          /* vmovups xmm1,[plus] */
    p = put(p, "\xeb\x00", 2); jmp_add = p - 1;                         /* jmp add */
    odd = p;
    p = put(p, "\xc5\xf8\x10\x0d", 4); p = rel(p, d->minus, 0);         /* vmovups xmm1,[minus] */
    add = p;
    p = put(p, "\xc5\xe0\x58\xd9", 4);                                  /* vaddps xmm3,xmm3,xmm1 */
    plain = p;
    p = put(p, store, sizeof store);                                    /* vmovups [rbx+0xa0],xmm3 */
    p = put(p, "\xe9", 1); p = rel(p, site + 8, 0);                     /* jmp back */
    if (p > cave + DATA) {
        runtime_vr_logt("stereo", "Stereo off: hook code too long");
        return;
    }
    *jz = (unsigned char)(plain - (jz + 1));
    *jne1 = (unsigned char)(plain - (jne1 + 1));
    *jne2 = (unsigned char)(plain - (jne2 + 1));
    *jnz_odd = (unsigned char)(odd - (jnz_odd + 1));
    *jmp_add = (unsigned char)(add - (jmp_add + 1));
    half_setting = separation * 0.5f; /* applied once the headset session runs */
    data = d;

    DWORD old;
    if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        data = NULL;
        runtime_vr_logt("stereo", "Stereo off: the camera store could not be patched");
        return;
    }
    unsigned char jump[8] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t there = (int32_t)((intptr_t)cave - (intptr_t)(site + 5));
    memcpy(jump + 1, &there, 4);
    memcpy(site, jump, sizeof jump);
    VirtualProtect(site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    runtime_vr_logt("stereo", "Stereo: main camera position hook in at %#x (eye separation %.2f game units across the view, "
                    "alternating per frame once the headset session runs)", STORE_SITE, separation);
}
#else
/* The Windows build only (the Linux runtime keeps the store for its title camera). */
void runtime_vr_stereo_start(unsigned char *image, size_t size) { (void)image; (void)size; }
void runtime_vr_stereo_set_active(int on) { (void)on; }
#endif
