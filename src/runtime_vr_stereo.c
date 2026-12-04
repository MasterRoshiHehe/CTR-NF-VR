/* CTR NF VR: the main render camera hook (step 3 proof 1 stereo, step 4a head tracking;
 * docs/vr/step4a-head-tracking.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The render camera's view matrix is written once per pass and frame in 0xaf6xxx (USA 1.21; rbx
 * the camera, r15 the pass): its rows at +0x70, +0x80, +0x90 and, last,
 *   0xaf7326  vmovups [rbx+0xa0], xmm3      (the translation row)
 * just after 0x148f730 built the projection at +0xb0 (from _fov +0x3c, aspect +0x40, near +0x64,
 * far +0x68; m23 = -1: the camera looks down -z, +x right, +y up; the world is z up).
 * Reflection passes branch away before (0xaf72b8, _isReflectionPass +0x150).
 * The store jumps to a few instructions next to the image that do the store, and then, for the
 * pass named "main" (CPreRenderUpdatePass::_cameraName +0x138): count it, stamp it with the time
 * stamp counter, keep the camera's address and, when a hook is set, call it (Windows x64
 * convention, all registers the game may still use saved: rdx, r8-r11, ymm0-15; rax, rcx, xmm1
 * and the flags are written again before they are read after the store: 0xaf733b, 0xaf733f,
 * 0xaf732e, 0xaf7358). The hook (gpu/shim/bbport_vr.cpp) rewrites the view matrix and the
 * projection for one eye. */
#include "runtime_vr_stereo.h"
#include "runtime_vr_log.h"
#include <ctype.h>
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
    volatile uint64_t hook; /* RuntimeVrCameraHook, 0 none */
};
#define DATA 0x1000 /* the second page, read-write (was 0x400 in the code page) */

static struct stereo_data *data;

int runtime_vr_stereo_on(void) { return data != NULL; }
uint32_t runtime_vr_stereo_stores(void) { return data ? data->count : 0; }
uint64_t runtime_vr_stereo_store_tsc(void) { return data ? data->tsc : 0; }
uint64_t runtime_vr_stereo_camera(void) { return data ? data->camera : 0; }

/* The hook the headset asked for. It can be set before runtime_vr_stereo_start has patched the
 * store (the headset session often starts first), so it is kept here and handed to the cave when
 * the cave is ready. hook_lock orders the two. */
static uint64_t wanted_hook;
static volatile char hook_lock;
static void lock_hook(void) { while (__atomic_test_and_set(&hook_lock, __ATOMIC_ACQUIRE)) {} }
static void unlock_hook(void) { __atomic_clear(&hook_lock, __ATOMIC_RELEASE); }

void runtime_vr_stereo_set_hook(RuntimeVrCameraHook hook) {
    const uint64_t value = (uint64_t)(uintptr_t)hook;
    lock_hook();
    const int changed = wanted_hook != value;
    wanted_hook = value;
    /* one aligned 8-byte write: the game thread sees the old or the new one */
    if (data) data->hook = value;
    const int live = data != NULL;
    unlock_hook();
    if (!changed) return;
    runtime_vr_logt("stereo", "Camera hook %s%s", hook ? "on (the headset drives the main camera)"
                                                       : "off (the game's own camera)",
                    live ? "" : ", from when the camera store is patched");
}

#ifdef _WIN32
/* <port>\vr\vr.ini (the folder above bin\): enabled. */
static int read_settings(void) {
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
            /* two pages: code (made execute-read once written), then data (read-write) */
            unsigned char *p = VirtualAlloc((void *)want, 0x2000, MEM_RESERVE | MEM_COMMIT,
                                            PAGE_READWRITE);
            if (!p) continue;
            const int64_t d = (int64_t)(uintptr_t)p - (int64_t)(uintptr_t)site;
            if (d > -0x70000000LL && d < 0x70000000LL) return p;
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
    /* The view the function keeps on its stack (the four rows, saved at 0xaf72e2..0xaf730c and read
     * back at 0xaf765c..0xaf7683 into the frame's view constants, which the lighting, shadow and
     * fog shaders use to find world positions from depth). The hook writes the head-tracked view
     * there too, or those shaders light each eye's picture as if seen from the game's camera. */
    static const struct { uint32_t at; unsigned char bytes[5]; } stack_view[8] = {
        {0xaf72e2, {0xc5, 0xf8, 0x11, 0x45, 0x90}}, {0xaf72f0, {0xc5, 0xf8, 0x11, 0x4d, 0xa0}},
        {0xaf72fe, {0xc5, 0xf8, 0x11, 0x55, 0xb0}}, {0xaf730c, {0xc5, 0xf8, 0x11, 0x5d, 0xc0}},
        {0xaf765c, {0xc5, 0x78, 0x10, 0x45, 0x90}}, {0xaf7668, {0xc5, 0x78, 0x10, 0x7d, 0xa0}},
        {0xaf7674, {0xc5, 0xf8, 0x10, 0x6d, 0xb0}}, {0xaf7683, {0xc5, 0xf8, 0x10, 0x75, 0xc0}}};
    if (!read_settings()) return; /* VR off: nothing to say beyond the xr log */
    if (size < STORE_SITE + 16 || memcmp(image + STORE_SITE, store, sizeof store) ||
        memcmp(image + STORE_SITE - 16, rows, sizeof rows) || memcmp(image + FOV_SITE, fov, sizeof fov) ||
        size < 0xaf7700) {
        runtime_vr_logt("stereo", "Camera hook off: unexpected code at the camera store %#x (not USA "
                        "1.21, or another patch there)", STORE_SITE);
        return;
    }
    for (int k = 0; k < 8; ++k) {
        if (memcmp(image + stack_view[k].at, stack_view[k].bytes, 5)) {
            runtime_vr_logt("stereo", "Camera hook off: unexpected code at %#x (the view kept on the "
                            "stack)", stack_view[k].at);
            return;
        }
    }
    unsigned char *site = image + STORE_SITE;
    unsigned char *cave = near_page(site);
    if (!cave) {
        runtime_vr_logt("stereo", "Camera hook off: no memory within reach of the camera store");
        return;
    }
    struct stereo_data *d = (struct stereo_data *)(cave + DATA);
    memset(d, 0, sizeof *d);
    unsigned char *p = cave, *jz, *jne1, *jne2, *jz_hook, *back;
    p = put(p, store, sizeof store);               /* vmovups [rbx+0xa0],xmm3 (the game's store) */
    p = put(p, "\x49\x8b\x87\x38\x01\x00\x00", 7); /* mov rax,[r15+0x138] (_cameraName) */
    p = put(p, "\x48\x85\xc0", 3);                 /* test rax,rax */
    p = put(p, "\x0f\x84\0\0\0\0", 6); jz = p - 4;   /* jz back */
    p = put(p, "\x81\x38\x6d\x61\x69\x6e", 6);     /* cmp dword [rax],"main" */
    p = put(p, "\x0f\x85\0\0\0\0", 6); jne1 = p - 4; /* jne back */
    p = put(p, "\x80\x78\x04\x00", 4);             /* cmp byte [rax+4],0 */
    p = put(p, "\x0f\x85\0\0\0\0", 6); jne2 = p - 4; /* jne back */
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
    p = put(p, "\x48\x8b\x05", 3); p = rel(p, (void *)&d->hook, 0);     /* mov rax,[hook] */
    p = put(p, "\x48\x85\xc0", 3);                                      /* test rax,rax */
    p = put(p, "\x0f\x84\0\0\0\0", 6); jz_hook = p - 4;                 /* jz back */
    /* A frame of our own below the game's stack (past a 128-byte red zone), 32-byte aligned. */
    p = put(p, "\x48\x8d\x64\x24\x80", 5);                             /* lea rsp,[rsp-0x80] */
    p = put(p, "\x55", 1);                                              /* push rbp */
    p = put(p, "\x48\x89\xe5", 3);                                      /* mov rbp,rsp */
    p = put(p, "\x48\x83\xe4\xe0", 4);                                  /* and rsp,-32 */
    p = put(p, "\x48\x81\xec\x40\x02\x00\x00", 7);                     /* sub rsp,0x240 */
    /* mov [rsp+0x200+8k], rdx/r8/r9/r10/r11 */
    static const unsigned char gpr_store[5][4] = {{0x48, 0x89, 0x94, 0x24}, {0x4c, 0x89, 0x84, 0x24},
                                                  {0x4c, 0x89, 0x8c, 0x24}, {0x4c, 0x89, 0x94, 0x24},
                                                  {0x4c, 0x89, 0x9c, 0x24}};
    for (int k = 0; k < 5; ++k) {
        const int32_t off = 0x200 + 8 * k;
        p = put(p, gpr_store[k], 4); p = put(p, &off, 4);
    }
    /* vmovdqu [rsp+32k], ymmk */
    for (int k = 0; k < 16; ++k) {
        const unsigned char op[5] = {0xc5, (unsigned char)(k < 8 ? 0xfe : 0x7e), 0x7f,
                                     (unsigned char)(0x84 | ((k & 7) << 3)), 0x24};
        const int32_t off = 32 * k;
        p = put(p, op, 5); p = put(p, &off, 4);
    }
    p = put(p, "\x48\x89\xd9", 3);                                      /* mov rcx,rbx (camera) */
    p = put(p, "\x8b\x15", 2); p = rel(p, (void *)&d->count, 0);        /* mov edx,[count] */
    p = put(p, "\x48\x83\xec\x20", 4);                                  /* sub rsp,32 (home space) */
    p = put(p, "\xff\xd0", 2);                                          /* call rax */
    p = put(p, "\x48\x83\xc4\x20", 4);                                  /* add rsp,32 */
    for (int k = 0; k < 16; ++k) {                                      /* vmovdqu ymmk,[rsp+32k] */
        const unsigned char op[5] = {0xc5, (unsigned char)(k < 8 ? 0xfe : 0x7e), 0x6f,
                                     (unsigned char)(0x84 | ((k & 7) << 3)), 0x24};
        const int32_t off = 32 * k;
        p = put(p, op, 5); p = put(p, &off, 4);
    }
    for (int k = 0; k < 5; ++k) {                                       /* mov rdx/r8..r11,[...] */
        unsigned char op[4];
        memcpy(op, gpr_store[k], 4);
        op[1] = 0x8b;
        const int32_t off = 0x200 + 8 * k;
        p = put(p, op, 4); p = put(p, &off, 4);
    }
    p = put(p, "\x48\x89\xec", 3);                                      /* mov rsp,rbp */
    p = put(p, "\x5d", 1);                                              /* pop rbp */
    p = put(p, "\x48\x8d\xa4\x24\x80\x00\x00\x00", 8);                 /* lea rsp,[rsp+0x80] */
    /* The view as the hook left it, into the function's stack copy (xmm1 is free here). */
    p = put(p, "\xc5\xf8\x10\x4b\x70", 5);                             /* vmovups xmm1,[rbx+0x70] */
    p = put(p, "\xc5\xf8\x11\x4d\x90", 5);                             /* vmovups [rbp-0x70],xmm1 */
    p = put(p, "\xc5\xf8\x10\x8b\x80\x00\x00\x00", 8);             /* vmovups xmm1,[rbx+0x80] */
    p = put(p, "\xc5\xf8\x11\x4d\xa0", 5);                             /* vmovups [rbp-0x60],xmm1 */
    p = put(p, "\xc5\xf8\x10\x8b\x90\x00\x00\x00", 8);             /* vmovups xmm1,[rbx+0x90] */
    p = put(p, "\xc5\xf8\x11\x4d\xb0", 5);                             /* vmovups [rbp-0x50],xmm1 */
    p = put(p, "\xc5\xf8\x10\x8b\xa0\x00\x00\x00", 8);             /* vmovups xmm1,[rbx+0xa0] */
    p = put(p, "\xc5\xf8\x11\x4d\xc0", 5);                             /* vmovups [rbp-0x40],xmm1 */
    back = p;
    p = put(p, "\xe9", 1); p = rel(p, site + 8, 0);                     /* jmp back into the game */
    if (p > cave + DATA) {
        runtime_vr_logt("stereo", "Camera hook off: hook code too long");
        return;
    }
    unsigned char *const jumps[4] = {jz, jne1, jne2, jz_hook};
    for (int k = 0; k < 4; ++k) {
        const int32_t to = (int32_t)(back - (jumps[k] + 4));
        memcpy(jumps[k], &to, 4);
    }
    if (!seal_code(cave)) {
        runtime_vr_logt("stereo", "Camera hook off: the hook code could not be made execute-read");
        return;
    }
    lock_hook();
    d->hook = wanted_hook; /* a hook set before the cave was ready */
    data = d;
    unlock_hook();

    DWORD old;
    if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        lock_hook();
        data = NULL;
        unlock_hook();
        runtime_vr_logt("stereo", "Camera hook off: the camera store could not be patched");
        return;
    }
    unsigned char jump[8] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t there = (int32_t)((intptr_t)cave - (intptr_t)(site + 5));
    memcpy(jump + 1, &there, 4);
    memcpy(site, jump, sizeof jump);
    VirtualProtect(site, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    runtime_vr_logt("stereo", "Camera hook in at the main camera store %#x (the headset drives the "
                    "camera once its session runs)%s", STORE_SITE,
                    d->hook ? "; camera hook on" : "");
}
#else
/* The Windows build only (the Linux runtime keeps the store for its title camera). */
void runtime_vr_stereo_start(unsigned char *image, size_t size) { (void)image; (void)size; }
#endif
