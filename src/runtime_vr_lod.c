/* CTR NF VR: the shader detail distance (far detail in VR; docs/vr/step4a-head-tracking.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Each frame, a scene pass's setup (0x3594d0, USA 1.21; r15 the pass) hands its level-of-detail
 * parameters (igSceneRenderPass._lodParameters +0x188, an igRenderLodParameters: rbx) to its render
 * view ([r15+0x168]: rax), which the shaders read as ig_shader_lod:
 *   0x35985b  mov ecx,[rbx+0xc]          _shaderLodDistance
 *   0x35985e  mov [rax+0x150],ecx        the view's _shaderLodDistance
 *   0x359864  vmovss [rax+0x154],xmm0    the fade (computed before from _shaderLodFadeAmount +0x10)
 * Beyond that distance the shaders draw surfaces with less detail. In VR the eye sits in the kart
 * and sees much farther ahead than the chase camera, so the line is close and the ground beyond
 * it flat. The two moves jump to a few instructions next to the image that keep the distance for
 * the log and multiply a positive one by the scale (ymm1 saved around it; the flags are not read
 * before they are set again: 0x359864 vmovss, then a jmp). */
#include "runtime_vr_lod.h"
#include "runtime_vr_log.h"
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define LOD_SITE 0x35985b

struct lod_data {
    volatile uint32_t seen;  /* the newest distance's bits */
    volatile uint32_t count;
    volatile float scale;
};
#define DATA 0x1000 /* the second page, read-write (was 0x200 in the code page) */

static struct lod_data *data;

int runtime_vr_lod_on(void) { return data != NULL; }
void runtime_vr_lod_set_scale(float scale) {
    if (data) data->scale = scale;
}
float runtime_vr_lod_seen(void) {
    float f = 0.0f;
    if (data) {
        const uint32_t bits = data->seen;
        memcpy(&f, &bits, 4);
    }
    return f;
}
uint32_t runtime_vr_lod_count(void) { return data ? data->count : 0; }

#ifdef _WIN32
/* A page within rel32 reach of the site (as runtime_vr_stereo.c does it). */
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
static unsigned char *rel(unsigned char *p, const volatile void *target, int tail) {
    const int32_t d = (int32_t)((intptr_t)target - (intptr_t)(p + 4 + tail));
    memcpy(p, &d, 4);
    return p + 4;
}

void runtime_vr_lod_start(unsigned char *image, size_t size) {
    /* mov ecx,[rbx+0xc]; mov [rax+0x150],ecx; vmovss [rax+0x154],xmm0 */
    static const unsigned char code[17] = {0x8b, 0x4b, 0x0c, 0x89, 0x88, 0x50, 0x01, 0x00, 0x00,
                                           0xc5, 0xfa, 0x11, 0x80, 0x54, 0x01, 0x00, 0x00};
    /* before it: mov rax,[r15+0x168] (the render view) */
    static const unsigned char view[7] = {0x49, 0x8b, 0x87, 0x68, 0x01, 0x00, 0x00};
    if (size < LOD_SITE + sizeof code || memcmp(image + LOD_SITE, code, sizeof code) ||
        memcmp(image + LOD_SITE - sizeof view, view, sizeof view)) {
        runtime_vr_logt("far", "Shader detail distance off: unexpected code at %#x (not USA 1.21, "
                        "or another patch there)", LOD_SITE);
        return;
    }
    unsigned char *site = image + LOD_SITE;
    unsigned char *cave = near_page(site);
    if (!cave) {
        runtime_vr_logt("far", "Shader detail distance off: no memory within reach of %#x", LOD_SITE);
        return;
    }
    struct lod_data *d = (struct lod_data *)(cave + DATA);
    memset((void *)d, 0, sizeof *d);
    d->scale = 1.0f;
    unsigned char *p = cave, *skip;
    p = put(p, code, 3);                                   /* mov ecx,[rbx+0xc] */
    p = put(p, "\x89\x0d", 2); p = rel(p, &d->seen, 0);    /* mov [rip+seen],ecx */
    p = put(p, "\xff\x05", 2); p = rel(p, &d->count, 0);   /* inc dword [rip+count] */
    p = put(p, "\x85\xc9", 2);                             /* test ecx,ecx */
    p = put(p, "\x7e\x00", 2); skip = p - 1;               /* jle (none, or not a distance) */
    p = put(p, "\x48\x8d\xa4\x24\x60\xff\xff\xff", 8);     /* lea rsp,[rsp-0xa0] (past the red zone) */
    p = put(p, "\xc5\xfc\x11\x0c\x24", 5);                 /* vmovups [rsp],ymm1 */
    p = put(p, "\xc5\xf9\x6e\xc9", 4);                     /* vmovd xmm1,ecx */
    p = put(p, "\xc5\xf2\x59\x0d", 4); p = rel(p, &d->scale, 0); /* vmulss xmm1,xmm1,[rip+scale] */
    p = put(p, "\xc5\xf9\x7e\xc9", 4);                     /* vmovd ecx,xmm1 */
    p = put(p, "\xc5\xfc\x10\x0c\x24", 5);                 /* vmovups ymm1,[rsp] */
    p = put(p, "\x48\x8d\xa4\x24\xa0\x00\x00\x00", 8);     /* lea rsp,[rsp+0xa0] */
    *skip = (unsigned char)(p - (skip + 1));
    p = put(p, code + 3, 6);                               /* mov [rax+0x150],ecx (the game's) */
    p = put(p, "\xe9", 1); p = rel(p, site + 9, 0);        /* jmp back: the fade store */
    if (p > cave + DATA) {
        runtime_vr_logt("far", "Shader detail distance off: code too long");
        return;
    }
    if (!seal_code(cave)) {
        runtime_vr_logt("far", "Shader detail distance off: the hook code could not be made execute-read");
        return;
    }
    DWORD old;
    if (!VirtualProtect(site, 9, PAGE_EXECUTE_READWRITE, &old)) {
        runtime_vr_logt("far", "Shader detail distance off: %#x could not be patched", LOD_SITE);
        return;
    }
    unsigned char jump[9] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    const int32_t there = (int32_t)((intptr_t)cave - (intptr_t)(site + 5));
    memcpy(jump + 1, &there, 4);
    data = d;
    memcpy(site, jump, sizeof jump);
    VirtualProtect(site, 9, old, &old);
    FlushInstructionCache(GetCurrentProcess(), NULL, 0);
    runtime_vr_logt("far", "Shader detail distance hook in at %#x (scaled in VR races)", LOD_SITE);
}
#else
void runtime_vr_lod_start(unsigned char *image, size_t size) { (void)image; (void)size; }
#endif
