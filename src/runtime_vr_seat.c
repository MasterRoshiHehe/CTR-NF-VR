/* CTR NF VR: the kart the race camera follows, for the first-person seat camera (step 4b;
 * docs/vr/step4b-seat-camera.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The race camera's update (CKartCamera, 0xc890c0, USA 1.21; r15 the camera) finds its kart like
 * this, and the seat does the same, read only, on the same (main) thread:
 *   0xc89128  mov rax,[r15+0x1d0]          the handle of what it follows (set by 0xc8ade0 from
 *                                          the camera's player, or +0x278 when set)
 *             (flags 0x10000000: resolve 0x149fca0; object at +0x28; flags 0x20000000: the
 *              object's own handle at +0x10, again)
 *   0xc89162  mov rdi,[0x2ab99b8]; mov rsi,object; call 0xc0fa60   its kart part (0: no kart)
 *   0xc8917d  cmp byte [kart+0x14c],1      otherwise the camera takes another path
 *   0xc8927d  call 0x3dc410 (out, kart)    the kart's rotation (4 floats, w last)
 *   0xc89282  the vector at 0x2adb3c8 ((1,0,0), set at 0x11d41b0) turned by it: forward
 *   0xc897c7  the vector at 0x2adb3bc ((0,0,1), set at 0x11d41a5) turned by it: up
 *   0xc8986b  call 0x3dc720 (out, kart)    the kart's position
 * A vector v is turned as the camera turns it (0xc892a8..0xc89302): t = 2 (v x q),
 * v' = v + w t + t x q, with q the first three floats and w the fourth.
 * The active gameplay camera (as src/runtime_replay_play.c finds it): 0xc4b110() +0x58 -> 0xc4b230;
 * the race camera when its meta (vtable slot 0) is the one stored at 0x2ac42e8.
 *
 * What the race camera follows is the driver: 0xc0fa60 is CEntityAttachmentSystem's "what is this
 * entity attached to" (the system's _Instance is 0x2ab99b8; 0xbabcb0 gives the entity's
 * CEntityAttachmentNode, whose _parent +0x28 node's _entity +0x30 is returned), and the driver
 * entity is attached to its kart. The driver's head, as the game's own scripts ask for it
 * (CBoltNodes getBoltWorldPositionV2_VSC, 0x109cbc0 -> 0x1026fc0 -> 0xc11d50 -> 0xb3b940):
 *   0xb3c3d6  the bolt point named "EBOLT_HEAD", kept at 0x2ab1788 (0xb3c432)
 *   0xc11d77  the entity's model component at +0xb0
 *   0xb3b740  (model component, bolt point, matrix in/out): true with the bolt point's world
 *            matrix (rows; the position in row 3), following the animated skeleton, so it is
 *            right for every character and every custom character with a head bone. */
#include "runtime_vr_seat.h"
#include "runtime_vr_log.h"
#include <math.h>
#include <string.h>

#define ABI __attribute__((sysv_abi))

typedef void *(ABI *CameraInstanceFn)(void);
typedef void *(ABI *ActiveCameraFn)(void *boxes);
typedef void *(ABI *MetaOfFn)(void *object);
typedef void (ABI *ResolveHandleFn)(void **slot);
typedef void *(ABI *KartPartFn)(void *table, void *object);
typedef void (ABI *GetVectorFn)(float *out, void *kart);

static unsigned char *game;
static CameraInstanceFn camera_instance;
static ActiveCameraFn active_camera;
static ResolveHandleFn resolve_handle;
static KartPartFn kart_part;
static GetVectorFn get_rotation, get_position;

#define KART_CAMERA_META 0x2ac42e8
#define KART_PART_TABLE 0x2ab99b8
#define FORWARD_AXIS 0x2adb3c8
#define UP_AXIS 0x2adb3bc
#define HEAD_BOLT 0x2ab1788
/* CCutsceneManager::_Instance (after its metadata slots; scripts/patches.py cutscene_state, as
 * src/runtime_cinematic.c uses it) and its meta (registered at 0x1842424): while its
 * _activeCutsceneData (+0xa0) is set, a cutscene plays; the camera fly-over before a race is one
 * (CCutsceneData _isFlybyIntro +0x30). The race camera stays the active gameplay camera during the
 * fly-over, so without this check the seat drew it from the kart. */
#define CUTSCENE_MANAGER 0x2ab67f0
#define CUTSCENE_META 0x2ab66b0
#define CUTSCENE_ACTIVE 0xa0
/* Hiding the player's own driver from the camera only (experiment, cloud.25): the driver's model
 * component (entity +0xb0) keeps its igModelInstance at +0x28 (0xb3b904 reads its _transform
 * +0x30 there). igModelInstance (meta 0x2a28b70, registered at 0x16f551e) has
 * _forceViewportDisableFlags (+0x21, reflection), a byte of viewports the model is not drawn in.
 * Bit 0 is taken to be the first (the player's) viewport; shadows are drawn from the lights, so
 * the driver should still cast its full shadow. To be proven in the headset. */
#define MODEL_INSTANCE_META 0x2a28b70
#define VIEWPORT_DISABLE 0x21

typedef _Bool (ABI *BoltMatrixFn)(void *model, void *bolt, float matrix[16]);
static BoltMatrixFn bolt_matrix;
static void *followed; /* the driver entity of the last runtime_vr_seat_kart (main thread) */
/* What the last runtime_vr_seat_kart saw: 0 no gameplay camera, 1 another camera than the race
 * camera (intro, countdown, finish: still in the race), 2 the race camera and its driver. */
static int last_status;

/* Hiding the player's own head: the game's own head shrink (CDriverAnimComponent, the one the TNT
 * crate uses so it fits on the driver's head):
 *   0xe20cd0  request (component): when _shrinkHeadRequestCount (+0x40) is 0, sends
 *             "ActivateHeadShrink" to the driver's animation (entity +0x18, vtable +0x110); +1
 *   0xe20d10  release (component): -1; at 0 sends "DeactivateHeadShrink"
 *   0x3dbf90  (entity, component meta, 0): the entity's component of that type; the TNT crate
 *             (0xe3f408) asks for CDriverAnimComponent's meta, kept at 0x2ab89e0
 * The shrunk head sits at the eye, inside the camera's near plane. */
typedef void *(ABI *ComponentFn)(void *entity, void *meta, int index);
typedef void (ABI *ShrinkFn)(void *component);
static ComponentFn component_of;
static ShrinkFn shrink_request, shrink_release;
#define DRIVER_ANIM_META 0x2ab89e0
#define DRIVER_ANIM_VTABLE 0x2602a58
static void *shrunk;   /* the component this seat asked to shrink (its request still counted) */
static void *orphan;   /* one whose request was left counted when the race camera went away */
/* The local player (src/runtime_replay_play.c local_player): the players list (0x2ad1160) +0x10,
 * the first with a slot (+0x20) of 0..7; its driver's name (a game string) at +0x88. */
#define PLAYERS 0x2ad1160

static const struct {
    uint32_t at;
    unsigned char bytes[16];
    unsigned char n;
} expected[] = {
    /* the race camera's own steps (the call targets are in the rel32s) */
    {0xc89128, {0x49, 0x8b, 0x87, 0xd0, 0x01, 0x00, 0x00}, 7},                  /* mov rax,[r15+0x1d0] */
    {0xc89162, {0x48, 0x8b, 0x3d, 0x4f, 0x08, 0xe3, 0x01, 0x48, 0x89, 0xde, 0xe8, 0xef, 0x68, 0xf8,
                0xff}, 15},                                                    /* [0x2ab99b8]; call 0xc0fa60 */
    {0xc8917d, {0x41, 0x80, 0xbe, 0x4c, 0x01, 0x00, 0x00, 0x01}, 8},            /* cmp byte [r14+0x14c],1 */
    {0xc8927a, {0x4c, 0x89, 0xf6, 0xe8, 0x8e, 0x31, 0x75, 0xff, 0xc5, 0xfa, 0x10, 0x05, 0x42, 0x21,
                0xe5, 0x01}, 16},                                              /* call 0x3dc410; [0x2adb3cc] */
    {0xc8928a, {0xc5, 0xfa, 0x10, 0x0d, 0x36, 0x21, 0xe5, 0x01}, 8},            /* vmovss xmm1,[0x2adb3c8] */
    {0xc897c7, {0xc5, 0xfa, 0x10, 0x05, 0xf1, 0x1b, 0xe5, 0x01, 0xc5, 0xfa, 0x10, 0x0d, 0xe5, 0x1b,
                0xe5, 0x01}, 16},                                              /* [0x2adb3c0], [0x2adb3bc] */
    {0xc89868, {0x4c, 0x89, 0xf6, 0xe8, 0xb0, 0x2e, 0x75, 0xff}, 8},            /* call 0x3dc720 */
    /* the functions themselves */
    {0xc4b110, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x18}, 13},
    {0xc4b230, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x83, 0x7f, 0x0c, 0x00}, 11},
    {0xc0fa60, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec,
                0x10}, 15},
    {0x3dc410, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x30}, 11},
    {0x3dc720, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x48}, 13},
    {0x149fca0, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xfe}, 13},
    /* the attachment system's answer: the parent node's entity */
    {0xc0faca, {0x48, 0x8b, 0x43, 0x28, 0x48, 0x8b, 0x40, 0x30}, 8},
    /* igModelInstance's registration: lea rdi,[0x2a28b70] (its meta) */
    {0x16f551e, {0x48, 0x8d, 0x3d, 0x4b, 0x36, 0x33, 0x01}, 7},
    /* CCutsceneManager's registration: lea rdi,[0x2ab66b0] (its meta) */
    {0x1842424, {0x48, 0x8d, 0x3d, 0x85, 0x42, 0x27, 0x01}, 7},
};

/* The driver's head (optional: without these the seat keeps its fixed height). */
static const struct {
    uint32_t at;
    unsigned char bytes[22];
    unsigned char n;
} expected_head[] = {
    {0xb3c3d6, {0x48, 0x8d, 0x35, 0x7b, 0x89, 0x19, 0x01, 0xe8, 0x9e, 0x7c, 0xa3, 0x00}, 12}, /* "EBOLT_HEAD" */
    {0xb3c432, {0x48, 0x89, 0x1d, 0x4f, 0x53, 0xf7, 0x01}, 7},                    /* -> [0x2ab1788] */
    {0xc11d77, {0x48, 0x8b, 0xbb, 0xb0, 0x00, 0x00, 0x00, 0xe8, 0xbd, 0x9b, 0xf2, 0xff}, 12}, /* [+0xb0] */
    {0xb3b740, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x48}, 13},
    {0xb3b764, {0x0f, 0x84, 0x90, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x03, 0x48, 0x89, 0xdf, 0x4c, 0x89,
                0xf2, 0xff, 0x90, 0xe8, 0x00, 0x00, 0x00}, 21},                    /* call [rax+0xe8] */
};

static const struct {
    uint32_t at;
    unsigned char bytes[20];
    unsigned char n;
} expected_shrink[] = {
    {0x3dbf90, {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50}, 14},
    {0xe20cd0, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x83, 0x7b, 0x40, 0x00, 0x75,
                0x21, 0x48, 0x8b, 0x7b, 0x18}, 19},                         /* cmp [rbx+0x40],0 */
    {0xe20d10, {0xff, 0x4f, 0x40, 0x75, 0x26, 0x55, 0x48, 0x89, 0xe5, 0x48, 0x8b, 0x7f, 0x18}, 13},
    {0xe3f408, {0x48, 0x8b, 0x35, 0xd1, 0x95, 0xc7, 0x01, 0x31, 0xd2, 0x4c, 0x89, 0xf7, 0xe8, 0x77,
                0xcb, 0x59, 0xff}, 17},             /* [0x2ab89e0]; xor edx; call 0x3dbf90 */
};

void runtime_vr_seat_start(unsigned char *image, size_t size) {
    if (!image || size < UP_AXIS + 0x20) return;
    for (size_t i = 0; i < sizeof expected / sizeof expected[0]; ++i) {
        if (memcmp(image + expected[i].at, expected[i].bytes, expected[i].n)) {
            runtime_vr_logt("seat", "Seat camera off: unexpected code at %#x (not USA 1.21, or "
                            "another patch there)", (unsigned)expected[i].at);
            return;
        }
    }
    camera_instance = (CameraInstanceFn)(image + 0xc4b110);
    active_camera = (ActiveCameraFn)(image + 0xc4b230);
    resolve_handle = (ResolveHandleFn)(image + 0x149fca0);
    kart_part = (KartPartFn)(image + 0xc0fa60);
    get_rotation = (GetVectorFn)(image + 0x3dc410);
    get_position = (GetVectorFn)(image + 0x3dc720);
    game = image;
    for (size_t i = 0; i < sizeof expected_head / sizeof expected_head[0]; ++i) {
        if (memcmp(image + expected_head[i].at, expected_head[i].bytes, expected_head[i].n)) {
            runtime_vr_logt("seat", "Driver's head off: unexpected code at %#x (the seat keeps "
                            "seat_height)", (unsigned)expected_head[i].at);
            return;
        }
    }
    bolt_matrix = (BoltMatrixFn)(image + 0xb3b740);
    for (size_t i = 0; i < sizeof expected_shrink / sizeof expected_shrink[0]; ++i) {
        if (memcmp(image + expected_shrink[i].at, expected_shrink[i].bytes, expected_shrink[i].n)) {
            runtime_vr_logt("seat", "Hiding the driver's head off: unexpected code at %#x",
                            (unsigned)expected_shrink[i].at);
            return;
        }
    }
    component_of = (ComponentFn)(image + 0x3dbf90);
    shrink_request = (ShrinkFn)(image + 0xe20cd0);
    shrink_release = (ShrinkFn)(image + 0xe20d10);
}

static void *pointer_at(const void *p, size_t off) {
    void *v;
    memcpy(&v, (const unsigned char *)p + off, sizeof v);
    return v;
}

static int plausible(const void *p) {
    return (uintptr_t)p >= 0x10000 && !((uintptr_t)p & 7);
}

/* A game handle's object, as the race camera walks it (and runtime_elimination.c's
 * handle_object). */
static void *handle_object(void **slot) {
    for (int depth = 0; slot && depth < 16 && plausible(*slot); ++depth) {
        unsigned flags;
        memcpy(&flags, *slot, 4);
        if (flags & 0x10000000) resolve_handle(slot);
        if (!plausible(*slot)) return NULL;
        memcpy(&flags, *slot, 4);
        void *object = pointer_at(*slot, 0x28);
        if (!(flags & 0x20000000) || !plausible(object)) return plausible(object) ? object : NULL;
        slot = (void **)((unsigned char *)object + 0x10);
    }
    return NULL;
}

/* v turned by q as the race camera does it. */
static void turn(const float q[4], const float v[3], float out[3]) {
    const float t[3] = {2.0f * (v[1] * q[2] - v[2] * q[1]), 2.0f * (v[2] * q[0] - v[0] * q[2]),
                        2.0f * (v[0] * q[1] - v[1] * q[0])};
    out[0] = v[0] + q[3] * t[0] + (t[1] * q[2] - t[2] * q[1]);
    out[1] = v[1] + q[3] * t[1] + (t[2] * q[0] - t[0] * q[2]);
    out[2] = v[2] + q[3] * t[2] + (t[0] * q[1] - t[1] * q[0]);
}

static int finite_n(const float *v, int n) {
    for (int i = 0; i < n; ++i)
        if (!isfinite(v[i])) return 0;
    return 1;
}

void *runtime_vr_seat_race_camera(void) {
    if (!game) return NULL;
    void *instance = camera_instance();
    void *boxes = instance ? pointer_at(instance, 0x58) : NULL;
    void *camera = plausible(boxes) ? active_camera(boxes) : NULL;
    void *meta = pointer_at(game, KART_CAMERA_META);
    if (!plausible(camera) || !meta) return NULL;
    void **vtable = pointer_at(camera, 0);
    if (!plausible(vtable) || ((MetaOfFn)vtable[0])(camera) != meta) return NULL;
    return camera;
}

/* A cutscene (or the fly-over before a race) plays. */
static int cutscene_plays(void) {
    void *manager = pointer_at(game, CUTSCENE_MANAGER);
    void *meta = pointer_at(game, CUTSCENE_META);
    if (!plausible(manager) || !plausible(meta)) return 0;
    void **vtable = pointer_at(manager, 0);
    if (!plausible(vtable) || ((MetaOfFn)vtable[0])(manager) != meta) return 0;
    return pointer_at(manager, CUTSCENE_ACTIVE) != NULL;
}

int runtime_vr_seat_kart(float at[3], float forward[3], float up[3], const char **why) {
    const char *no = NULL;
    followed = NULL;
    last_status = 0;
    if (!game) no = "seat code not in place";
    void *instance = no ? NULL : camera_instance();
    void *boxes = instance ? pointer_at(instance, 0x58) : NULL;
    void *camera = plausible(boxes) ? active_camera(boxes) : NULL;
    void *meta = game ? pointer_at(game, KART_CAMERA_META) : NULL;
    if (!no && (!plausible(camera) || !meta)) no = "no gameplay camera";
    if (!no) {
        void **vtable = pointer_at(camera, 0);
        if (!plausible(vtable) || ((MetaOfFn)vtable[0])(camera) != meta)
            no = "the active camera is not the race camera (intro, countdown or finish)";
        else last_status = 2;
        if (!no && cutscene_plays())
            no = "a cutscene or the fly-over before the race plays (the game's camera)";
        if (no) last_status = 1;
    }
    void *object = no ? NULL : handle_object((void **)((unsigned char *)camera + 0x1d0));
    if (!no && !object) no = "the race camera follows nothing";
    void *kart = no ? NULL : kart_part(pointer_at(game, KART_PART_TABLE), object);
    if (!no && !plausible(kart)) no = "the race camera's target has no kart";
    if (!no && ((unsigned char *)kart)[0x14c] != 1) no = "the race camera's kart is not in the usual state";
    float q[4], p[4], axis_f[3], axis_u[3], f[3], u[3];
    if (!no) {
        memcpy(axis_f, game + FORWARD_AXIS, sizeof axis_f);
        memcpy(axis_u, game + UP_AXIS, sizeof axis_u);
        get_rotation(q, kart);
        get_position(p, kart);
        turn(q, axis_f, f);
        turn(q, axis_u, u);
        if (!finite_n(q, 4) || !finite_n(p, 3) || !finite_n(f, 3) || !finite_n(u, 3) ||
            fabsf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2] - 1.0f) > 0.05f ||
            fabsf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2] - 1.0f) > 0.05f)
            no = "the kart's rotation or position is not usable";
    }
    if (no) {
        if (last_status == 2) last_status = 1; /* the race camera without a usable kart */
        if (why) *why = no;
        return 0;
    }
    memcpy(at, p, 3 * sizeof(float));
    memcpy(forward, f, sizeof f);
    memcpy(up, u, sizeof u);
    followed = object;
    return 1;
}

const char *runtime_vr_seat_character(void) {
    static char name[48];
    if (!game || !followed) return NULL;
    void *players = pointer_at(game, PLAYERS);
    void *list = plausible(players) ? pointer_at(players, 0x10) : NULL;
    if (!plausible(list)) return NULL;
    int32_t count;
    memcpy(&count, (unsigned char *)list + 0xc, 4);
    void **items = pointer_at(list, 0x20);
    if (count <= 0 || count > 64 || !plausible(items)) return NULL;
    for (int i = 0; i < count; ++i) {
        void *player = items[i];
        uint32_t slot;
        if (!plausible(player)) continue;
        memcpy(&slot, (unsigned char *)player + 0x20, 4);
        if (slot > 7) continue;
        const char *driver = pointer_at(player, 0x88);
        if (!driver || (uintptr_t)driver < 0x10000) return NULL;
        /* a short name usable as a vr.ini key: letters, digits and _ only */
        size_t n = 0;
        for (size_t k = 0; driver[k] && n + 1 < sizeof name && k < 64; ++k) {
            const char c = driver[k];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
                name[n++] = c;
        }
        name[n] = 0;
        return n ? name : NULL;
    }
    return NULL;
}

/* The driver's CDriverAnimComponent, or NULL. */
static void *driver_anim(void *entity) {
    if (!component_of || !plausible(entity)) return NULL;
    void *meta = pointer_at(game, DRIVER_ANIM_META);
    void *component = plausible(meta) ? component_of(entity, meta, 0) : NULL;
    if (!plausible(component) || pointer_at(component, 0) != (void *)(game + DRIVER_ANIM_VTABLE))
        return NULL;
    return component;
}

static int32_t requests(void *component) {
    int32_t n;
    memcpy(&n, (unsigned char *)component + 0x40, 4);
    return n;
}

int runtime_vr_seat_hide_head(int want) {
    if (!shrink_request) return 0;
    if (last_status == 2 && want) {
        void *component = driver_anim(followed);
        if (component == shrunk) return shrunk != NULL;
        shrunk = NULL; /* another driver: the old one is not touched (it may be gone) */
        if (!component) return 0;
        if (component == orphan && requests(component) > 0) {
            shrunk = component; /* its earlier request is still counted: take it back */
        } else {
            shrink_request(component);
            shrunk = component;
            runtime_vr_logt("seat", "Driver's head hidden (the game's head shrink)");
        }
        orphan = NULL;
        return 1;
    }
    if (!shrunk) return 0;
    if (last_status >= 1) {
        /* still in the race (intro, countdown, finish, or seat_eye turned off): give the head back,
         * if the component is still the driver's and our request is still counted */
        if (pointer_at(shrunk, 0) == (void *)(game + DRIVER_ANIM_VTABLE) && requests(shrunk) > 0) {
            shrink_release(shrunk);
            runtime_vr_logt("seat", "Driver's head shown again");
        }
        orphan = NULL;
    } else {
        orphan = shrunk; /* no gameplay camera: not touched now, maybe taken back later */
    }
    shrunk = NULL;
    return 0;
}

int runtime_vr_seat_head(float head[3], const char **why) {
    const char *no = NULL;
    void *bolt = game ? pointer_at(game, HEAD_BOLT) : NULL;
    void *model = plausible(followed) ? pointer_at(followed, 0xb0) : NULL;
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (!bolt_matrix) no = "head code not in place";
    else if (!plausible(followed)) no = "no driver";
    else if (!plausible(bolt)) no = "the game has no head bolt point";
    else if (!plausible(model)) no = "the driver has no model";
    else if (!bolt_matrix(model, bolt, m)) no = "the driver's model has no head";
    else if (!finite_n(m, 16)) no = "the driver's head is not finite";
    if (no) {
        if (why) *why = no;
        return 0;
    }
    memcpy(head, m + 12, 3 * sizeof(float));
    return 1;
}

/* Is object an instance of the class with meta slot `slot` (or of a class derived from it)? As the
 * game checks it (0xc0fa60): the object's meta, then its parents (+0x40). */
static int is_a(void *object, uint32_t slot) {
    void *want = pointer_at(game, slot);
    void **vtable = plausible(object) ? pointer_at(object, 0) : NULL;
    if (!plausible(want) || !plausible(vtable)) return 0;
    void *meta = ((MetaOfFn)vtable[0])(object);
    for (int i = 0; i < 32 && plausible(meta); ++i, meta = pointer_at(meta, 0x40))
        if (meta == want) return 1;
    return 0;
}

static unsigned char *hidden;      /* the model instance this seat hid (bit 0 set by us) */
static unsigned char *hidden_lost; /* one left hidden when the race camera went away */

int runtime_vr_seat_hide_driver(int want, unsigned bits) {
    if (!game || !bits) return 0;
    bits &= 0xff;
    if (last_status == 2 && want) {
        void *model = plausible(followed) ? pointer_at(followed, 0xb0) : NULL;
        unsigned char *instance = plausible(model) ? pointer_at(model, 0x28) : NULL;
        if (instance && !is_a(instance, MODEL_INSTANCE_META)) instance = NULL;
        if (instance == hidden) {
            if (instance && (instance[VIEWPORT_DISABLE] & bits) != bits)
                instance[VIEWPORT_DISABLE] |= (unsigned char)bits; /* the game cleared it */
            return instance != NULL;
        }
        hidden = NULL; /* another driver: the old one is not touched (it may be gone) */
        if (!instance) return 0;
        const unsigned before = instance[VIEWPORT_DISABLE];
        instance[VIEWPORT_DISABLE] |= (unsigned char)bits;
        hidden = instance;
        if (instance != hidden_lost)
            runtime_vr_logt("seat", "Driver hidden from the camera: model instance %p, viewport "
                            "disable flags %#x -> %#x (cull flags %#x)", (void *)instance, before,
                            instance[VIEWPORT_DISABLE], instance[0x20]);
        hidden_lost = NULL;
        return 1;
    }
    if (!hidden) return 0;
    if (last_status >= 1) {
        if (is_a(hidden, MODEL_INSTANCE_META)) {
            hidden[VIEWPORT_DISABLE] &= (unsigned char)~bits;
            runtime_vr_logt("seat", "Driver shown to the camera again");
        }
        hidden_lost = NULL;
    } else {
        hidden_lost = hidden;
    }
    hidden = NULL;
    return 0;
}

