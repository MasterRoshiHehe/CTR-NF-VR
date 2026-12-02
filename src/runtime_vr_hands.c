/* CTR NF VR: the driver's own arms, hands and fingers follow the VR controllers (step 10a;
 * docs/vr/step10a-hands.md).
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * No hand models of our own: the character's own skinned arms are posed on top of its animation,
 * in the game's own bone code (USA 1.21):
 *
 * The driver entity's model (+0xb0, a CSkinnedModelInstance, vtable 0x254c468) keeps its
 * animation combiner at +0x48: a CHavokAnimationCombiner (vtable 0x2546c60; seen in the headset
 * test of cloud.29). Its slot +0xc0 is an empty function: Havok's animation job 0x9e6350 (its
 * address stored at 0x9e614d into the job table 0x2a651a8; argument a job, the combiner at
 * [job+0x18]) turns Havok's model-space pose into the matrices the model is drawn with:
 *   [c+0x18]          the igSkeleton2: bones at [[s+0x18]+0x20] (count [[s+0x18]+0xc]), each an
 *                     igSkeletonBone (_name +0x10, _parentIndex +0x18, _blendMatrixIndex +0x1c);
 *                     inverse bind matrices at [s+0x28], one per bone with a blend index, in order
 *   [c+0x28]          model space M[i] (_concatenatedBoneMatrixArray's data)        (output)
 *   [c+0x38]          skinning: S[blend] = inverseBind * M[i] (_concatenatedBlendMatrixArray)
 * Matrices are 4x4 floats, rows, row vectors (translation in row 3), as the bolt points read them
 * (0xa2bb70 reads [[model+0x48]+0x28]; 0xb3b740 multiplies by the model's world matrix:
 * [model+0x20]'s vtable +0x288, else the igModelInstance [model+0x28] +0x30).
 *
 * The hook goes on that job (its first 17 bytes, no RIP-relative operand, moved to a trampoline):
 * the game makes its matrices, then, for the player's own driver only, the arm, hand and finger
 * bones are turned (a two-bone reach to where the controller is, the hand turned like the
 * controller, the fingers curled by the buttons) and their model and skinning matrices, and those of
 * every bone under them, are written again the way the job writes them. Everything else of the
 * animation (body, head, legs) stays the game's. (The first build hooked igExternalAnimationCombiner
 * slot +0xc0, which the drivers do not use: nothing moved.) */
#include "runtime_vr_hands.h"
#include "runtime_vr_log.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <time.h>
#endif

#define ABI __attribute__((sysv_abi))

#define COMBINER_VTABLE 0x2546c60 /* CHavokAnimationCombiner */
#define MATRICES_JOB 0x9e6350
#define JOB_PROLOGUE 17

typedef void (ABI *JobFn)(void *job);
typedef void (ABI *WorldFn)(void *node, float out[16]);

static unsigned char *game;
static JobFn original_job;

#define MAX_BONES 1024

/* --- shared state (a small spin lock; held for copies only) ------------------------------------ */

static volatile int lock_word;
static void lock(void) {
    while (__atomic_exchange_n(&lock_word, 1, __ATOMIC_ACQUIRE)) {
    }
}
static void unlock(void) { __atomic_store_n(&lock_word, 0, __ATOMIC_RELEASE); }

static int64_t now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

static RuntimeVrHand input[2];
static int64_t input_ms;
static RuntimeVrHandsSettings settings = {1, 1, 0.0f, 0.0f, 0.0f};
static struct {
    void *combiner;
    float origin[3];  /* LOCAL space's origin, driver model space */
    float axis[3][3]; /* LOCAL x, y, z (one metre each), driver model space */
    float units;      /* model units per game unit */
    int64_t ms;
} seat;
static void *volatile target; /* the combiner to pose (the player's driver), or NULL */

/* status for the debug menu and the log (written on the posing thread) */
static char status[96] = "no race yet";

/* --- small maths (row vectors, rows of 4) ------------------------------------------------------ */

typedef float M4[16];

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void cross3(const float *a, const float *b, float *o) {
    const float x = a[1] * b[2] - a[2] * b[1], y = a[2] * b[0] - a[0] * b[2],
                z = a[0] * b[1] - a[1] * b[0];
    o[0] = x;
    o[1] = y;
    o[2] = z;
}
static float len3(const float *a) { return sqrtf(dot3(a, a)); }
static int norm3(float *a) {
    const float n = len3(a);
    if (!(n > 1e-6f) || !isfinite(n)) return 0;
    a[0] /= n;
    a[1] /= n;
    a[2] /= n;
    return 1;
}
static void sub3(const float *a, const float *b, float *o) {
    o[0] = a[0] - b[0];
    o[1] = a[1] - b[1];
    o[2] = a[2] - b[2];
}
static int finite_n(const float *v, int n) {
    for (int i = 0; i < n; ++i)
        if (!isfinite(v[i])) return 0;
    return 1;
}

static void mul4(const float *a, const float *b, float *o) {
    M4 r;
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] +
                           a[i * 4 + 3] * b[12 + j];
    memcpy(o, r, sizeof r);
}

/* Inverse of an affine matrix (rows 0-2 any invertible 3x3, column 3 = 0 0 0 1). */
static int inverse_affine(const float *m, float *o) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9],
                k = m[10];
    const float A = e * k - f * h, B = -(d * k - f * g), C = d * h - e * g;
    const float det = a * A + b * B + c * C;
    if (!(fabsf(det) > 1e-12f) || !isfinite(det)) return 0;
    const float id = 1.0f / det;
    M4 r = {0};
    r[0] = A * id;
    r[1] = -(b * k - c * h) * id;
    r[2] = (b * f - c * e) * id;
    r[4] = B * id;
    r[5] = (a * k - c * g) * id;
    r[6] = -(a * f - c * d) * id;
    r[8] = C * id;
    r[9] = -(a * h - b * g) * id;
    r[10] = (a * e - b * d) * id;
    for (int j = 0; j < 3; ++j) r[12 + j] = -(m[12] * r[j] + m[13] * r[4 + j] + m[14] * r[8 + j]);
    r[15] = 1.0f;
    memcpy(o, r, sizeof r);
    return finite_n(o, 16);
}

/* p * m (a point). */
static void xform_point(const float *p, const float *m, float *o) {
    float r[3];
    for (int j = 0; j < 3; ++j) r[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j];
    memcpy(o, r, sizeof r);
}
/* v * m (a direction). */
static void xform_dir(const float *v, const float *m, float *o) {
    float r[3];
    for (int j = 0; j < 3; ++j) r[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j];
    memcpy(o, r, sizeof r);
}

/* 3x3 rotations as row-vector matrices: v' = v * R. */
typedef float R3[9];

static void rot_axis(const float *axis, float angle, float *r) {
    const float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    const float x = axis[0], y = axis[1], z = axis[2];
    /* column-vector R then transposed for row vectors */
    const float cv[9] = {t * x * x + c,     t * x * y - s * z, t * x * z + s * y,
                         t * x * y + s * z, t * y * y + c,     t * y * z - s * x,
                         t * x * z - s * y, t * y * z + s * x, t * z * z + c};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 3 + j] = cv[j * 3 + i];
}

/* The rotation turning unit a onto unit b (shortest arc). */
static void rot_between(const float *a, const float *b, float *r) {
    float axis[3];
    cross3(a, b, axis);
    const float s = len3(axis), c = dot3(a, b);
    if (s < 1e-6f) {
        if (c > 0.0f) {
            const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
            memcpy(r, id, sizeof id);
            return;
        }
        float any[3] = {1, 0, 0};
        if (fabsf(a[0]) > 0.9f) any[0] = 0, any[1] = 1;
        cross3(a, any, axis);
        norm3(axis);
        rot_axis(axis, 3.14159265f, r);
        return;
    }
    axis[0] /= s;
    axis[1] /= s;
    axis[2] /= s;
    rot_axis(axis, atan2f(s, c), r);
}

/* rows 0-2 of m times r (turns the bone in model space about its own origin). */
static void turn_rows(float *m, const float *r) {
    for (int i = 0; i < 3; ++i) {
        const float x = m[i * 4], y = m[i * 4 + 1], z = m[i * 4 + 2];
        for (int j = 0; j < 3; ++j) m[i * 4 + j] = x * r[j] + y * r[3 + j] + z * r[6 + j];
    }
}

/* quaternions (x y z w) of row-vector rotations, for blending */
static void quat_of(const float *r, float *q) {
    /* column-vector matrix C = r^T: C[i][j] = r[j*3+i] */
    const float m00 = r[0], m11 = r[4], m22 = r[8];
    const float m01 = r[3], m10 = r[1], m02 = r[6], m20 = r[2], m12 = r[7], m21 = r[5];
    const float tr = m00 + m11 + m22;
    if (tr > 0) {
        const float s = sqrtf(tr + 1.0f) * 2;
        q[3] = 0.25f * s, q[0] = (m21 - m12) / s, q[1] = (m02 - m20) / s, q[2] = (m10 - m01) / s;
    } else if (m00 > m11 && m00 > m22) {
        const float s = sqrtf(1.0f + m00 - m11 - m22) * 2;
        q[3] = (m21 - m12) / s, q[0] = 0.25f * s, q[1] = (m01 + m10) / s, q[2] = (m02 + m20) / s;
    } else if (m11 > m22) {
        const float s = sqrtf(1.0f + m11 - m00 - m22) * 2;
        q[3] = (m02 - m20) / s, q[0] = (m01 + m10) / s, q[1] = 0.25f * s, q[2] = (m12 + m21) / s;
    } else {
        const float s = sqrtf(1.0f + m22 - m00 - m11) * 2;
        q[3] = (m10 - m01) / s, q[0] = (m02 + m20) / s, q[1] = (m12 + m21) / s, q[2] = 0.25f * s;
    }
}
static void rot_of_quat(const float *q, float *r) {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float cv[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w),
                         2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
                         2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 3 + j] = cv[j * 3 + i];
}
/* the rotation r scaled by t (0: none, 1: all of it) */
static void rot_part(const float *r, float t, float *o) {
    if (t >= 0.999f) {
        memcpy(o, r, sizeof(R3));
        return;
    }
    float q[4];
    quat_of(r, q);
    if (q[3] < 0) q[0] = -q[0], q[1] = -q[1], q[2] = -q[2], q[3] = -q[3];
    const float half = acosf(fminf(q[3], 1.0f));
    const float s = sinf(half);
    if (s < 1e-6f) {
        const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        memcpy(o, id, sizeof id);
        return;
    }
    const float h2 = half * t, k = sinf(h2) / s;
    const float p[4] = {q[0] * k, q[1] * k, q[2] * k, cosf(h2)};
    rot_of_quat(p, o);
}

/* the rotation part of a local matrix, without its scale, and back */
static void rows_scale(const float *m, float *scale) {
    for (int i = 0; i < 3; ++i) scale[i] = len3(m + i * 4);
}

/* --- the skeleton --------------------------------------------------------------------------- */

enum { FINGER_THUMB, FINGER_INDEX, FINGER_OTHER };
#define MAX_FINGERS 6
#define MAX_JOINTS 4

struct finger {
    int kind;
    int n;
    int joint[MAX_JOINTS];
    char name[32];
};

struct arm {
    int ok;              /* upper, fore and hand found */
    int upper, fore, hand;
    int nf;
    struct finger finger[MAX_FINGERS];
    int index_base, pinky_base, thumb_base; /* knuckle bones for the hand's own frame, -1 none */
    float hinge[MAX_FINGERS][MAX_JOINTS][3]; /* finger hinge axes in each joint's parent space */
    int hinge_ok[MAX_FINGERS][MAX_JOINTS];
};

static struct {
    void *skeleton;
    int count;
    int parent[MAX_BONES];
    int has_bind[MAX_BONES];
    int blend[MAX_BONES];  /* the bone's skinning matrix index, -1 none */
    int invk[MAX_BONES];   /* its inverse bind matrix index, -1 none */
    struct arm arm[2];
    float *bind;   /* count x 16, bind pose model space */
    float *work_m; /* count x 16 */
    float *work_l; /* count x 16 */
    unsigned char *changed;
    void *bones;
    int list_count;
} sk;

static void *ptr_at(const void *p, size_t off) {
    void *v;
    memcpy(&v, (const unsigned char *)p + off, sizeof v);
    return v;
}
static int plausible(const void *p) { return (uintptr_t)p >= 0x10000 && !((uintptr_t)p & 7); }

static const char *bone_name(void **bones, int i) {
    const char *n = plausible(bones[i]) ? ptr_at(bones[i], 0x10) : NULL;
    if (!n || (uintptr_t)n < 0x10000) return "";
    for (int k = 0; k < 64; ++k) {
        if (!n[k]) return n;
        if ((unsigned char)n[k] < 32 || (unsigned char)n[k] > 126) return "";
    }
    return "";
}

static int ci_contains(const char *s, const char *w) {
    const size_t n = strlen(w);
    for (; *s; ++s) {
        size_t k = 0;
        while (k < n && s[k] && ((s[k] | 32) == (w[k] | 32))) ++k;
        if (k == n) return 1;
    }
    return 0;
}

/* "Bone_L_Hand" style: the side marker and the part name at the end. */
static int is_side_bone(const char *name, int side, const char *part) {
    const char *mark = side == 0 ? "_L_" : "_R_";
    const char *at = NULL;
    for (const char *p = name; *p; ++p)
        if (p[0] == mark[0] && (p[1] | 32) == (mark[1] | 32) && p[2] == mark[2]) at = p + 3;
    if (!at && (name[0] | 32) == (mark[1] | 32) && name[1] == '_') at = name + 2; /* "L_Hand" */
    if (!at) return 0;
    const size_t a = strlen(at), b = strlen(part);
    if (a != b) return 0;
    for (size_t k = 0; k < a; ++k)
        if ((at[k] | 32) != (part[k] | 32)) return 0;
    return 1;
}

static int pos_dist2(const float *a, const float *b) {
    float d[3];
    sub3(a + 12, b + 12, d);
    return (int)dot3(d, d);
}

static void find_arm(void **bones, int count, int side, const float *M) {
    struct arm *a = &sk.arm[side];
    memset(a, 0, sizeof *a);
    a->upper = a->fore = a->hand = -1;
    a->index_base = a->pinky_base = a->thumb_base = -1;
    for (int i = 0; i < count; ++i) {
        const char *n = bone_name(bones, i);
        if (is_side_bone(n, side, "UpperArm")) a->upper = i;
        else if (is_side_bone(n, side, "Forearm")) a->fore = i;
        else if (is_side_bone(n, side, "Hand")) a->hand = i;
    }
    if (a->upper < 0 || a->fore < 0 || a->hand < 0) return;
    /* the forearm under the upper arm, the hand under the forearm (maybe through helper bones) */
    int ok = 0;
    for (int p = sk.parent[a->fore], d = 0; p >= 0 && d < 4; p = sk.parent[p], ++d)
        if (p == a->upper) ok = 1;
    int ok2 = 0;
    for (int p = sk.parent[a->hand], d = 0; p >= 0 && d < 4; p = sk.parent[p], ++d)
        if (p == a->fore) ok2 = 1;
    if (!ok || !ok2) return;
    a->ok = 1;
    /* fingers: chains starting at the hand's children */
    for (int i = 0; i < count && a->nf < MAX_FINGERS; ++i) {
        if (sk.parent[i] != a->hand) continue;
        const char *n = bone_name(bones, i);
        if (ci_contains(n, "attach") || ci_contains(n, "bolt") || ci_contains(n, "twist") ||
            ci_contains(n, "elbow") || ci_contains(n, "prop") || ci_contains(n, "weapon"))
            continue;
        /* a finger has at least one child (its middle joint) */
        int child = -1;
        for (int j = i + 1; j < count; ++j)
            if (sk.parent[j] == i) {
                child = j;
                break;
            }
        if (child < 0) continue;
        struct finger *f = &a->finger[a->nf++];
        f->kind = ci_contains(n, "thumb") ? FINGER_THUMB : FINGER_OTHER;
        snprintf(f->name, sizeof f->name, "%s", n);
        f->joint[f->n++] = i;
        for (int cur = child; cur >= 0 && f->n < MAX_JOINTS;) {
            f->joint[f->n++] = cur;
            int next = -1;
            for (int j = cur + 1; j < count; ++j)
                if (sk.parent[j] == cur) {
                    next = j;
                    break;
                }
            cur = next;
        }
    }
    /* thumb base; index = named Index, else the finger nearest the thumb; pinky = farthest */
    for (int k = 0; k < a->nf; ++k)
        if (a->finger[k].kind == FINGER_THUMB && a->thumb_base < 0) a->thumb_base = a->finger[k].joint[0];
    int index_k = -1;
    for (int k = 0; k < a->nf; ++k)
        if (a->finger[k].kind != FINGER_THUMB && ci_contains(a->finger[k].name, "index")) index_k = k;
    int near_k = -1, far_k = -1, near_d = 0x7fffffff, far_d = -1;
    for (int k = 0; k < a->nf; ++k) {
        if (a->finger[k].kind == FINGER_THUMB) continue;
        const int d = a->thumb_base >= 0
                          ? pos_dist2(M + 16 * a->finger[k].joint[0], M + 16 * a->thumb_base)
                          : k;
        if (d < near_d) near_d = d, near_k = k;
        if (d > far_d) far_d = d, far_k = k;
    }
    if (index_k < 0) index_k = near_k;
    if (index_k >= 0) {
        a->finger[index_k].kind = FINGER_INDEX;
        a->index_base = a->finger[index_k].joint[0];
    }
    for (int k = 0; k < a->nf; ++k)
        if (ci_contains(a->finger[k].name, "pinky") || ci_contains(a->finger[k].name, "little"))
            far_k = k;
    if (far_k >= 0 && far_k != index_k) a->pinky_base = a->finger[far_k].joint[0];
}

/* The hand's own frame from its knuckles (model space): fwd wrist -> knuckles, side little finger
 * -> index finger (or towards the thumb), n = fwd x side. 0 when the hand has too few fingers. */
static int hand_frame(const struct arm *a, const float *M, float fwd[3], float side[3], float n[3]) {
    const float *h = M + 16 * a->hand + 12;
    float k[3] = {0, 0, 0};
    int c = 0;
    for (int i = 0; i < a->nf; ++i) {
        if (a->finger[i].kind == FINGER_THUMB) continue;
        const float *p = M + 16 * a->finger[i].joint[0] + 12;
        k[0] += p[0], k[1] += p[1], k[2] += p[2];
        ++c;
    }
    if (!c) return 0;
    k[0] /= c, k[1] /= c, k[2] /= c;
    sub3(k, h, fwd);
    if (!norm3(fwd)) return 0;
    if (a->index_base >= 0 && a->pinky_base >= 0) {
        sub3(M + 16 * a->index_base + 12, M + 16 * a->pinky_base + 12, side);
    } else if (a->thumb_base >= 0) {
        sub3(M + 16 * a->thumb_base + 12, h, side);
    } else {
        return 0;
    }
    const float along = dot3(side, fwd);
    for (int i = 0; i < 3; ++i) side[i] -= along * fwd[i];
    if (!norm3(side)) return 0;
    cross3(fwd, side, n);
    return 1;
}

/* the finger hinge axes from the bind pose (fingers bend towards the palm) */
static void finger_hinges(struct arm *a, int side_index) {
    float fwd[3], side[3], n[3];
    if (!hand_frame(a, sk.bind, fwd, side, n)) return;
    /* palm: for a right hand (fingers forward, index side up) the palm faces left: -n; left: +n */
    float palm[3];
    for (int i = 0; i < 3; ++i) palm[i] = side_index == 1 ? -n[i] : n[i];
    for (int f = 0; f < a->nf; ++f) {
        struct finger *fi = &a->finger[f];
        for (int j = 0; j < fi->n; ++j) {
            const int b = fi->joint[j], p = sk.parent[b];
            a->hinge_ok[f][j] = 0;
            if (!sk.has_bind[b] || p < 0 || !sk.has_bind[p]) continue;
            float d[3];
            if (j + 1 < fi->n && sk.has_bind[fi->joint[j + 1]])
                sub3(sk.bind + 16 * fi->joint[j + 1] + 12, sk.bind + 16 * b + 12, d);
            else
                sub3(sk.bind + 16 * b + 12, sk.bind + 16 * p + 12, d);
            if (!norm3(d)) continue;
            float h[3];
            if (fi->kind == FINGER_THUMB) {
                cross3(d, palm, h);
            } else {
                const float along = dot3(side, d);
                for (int i = 0; i < 3; ++i) h[i] = side[i] - along * d[i];
            }
            if (!norm3(h)) continue;
            float move[3];
            cross3(h, d, move); /* where d goes turning about h */
            if (dot3(move, palm) < 0) h[0] = -h[0], h[1] = -h[1], h[2] = -h[2];
            /* into the parent's space (bind): rows of the parent's bind matrix */
            float inv[16];
            if (!inverse_affine(sk.bind + 16 * p, inv)) continue;
            float hp[3];
            xform_dir(h, inv, hp);
            if (!norm3(hp)) continue;
            memcpy(a->hinge[f][j], hp, sizeof hp);
            a->hinge_ok[f][j] = 1;
        }
    }
}

static int load_skeleton(void *combiner) {
    void *skeleton = ptr_at(combiner, 0x18);
    if (!plausible(skeleton)) return 0;
    void *list = ptr_at(skeleton, 0x18);
    if (!plausible(list)) return 0;
    int32_t count;
    memcpy(&count, (unsigned char *)list + 0xc, 4);
    void **bones = ptr_at(list, 0x20);
    /* the same skeleton as last time (a new one may come at the same address after a load) */
    if (skeleton == sk.skeleton && (void *)bones == sk.bones && count == sk.list_count)
        return sk.count > 0;
    sk.skeleton = skeleton;
    sk.bones = bones;
    sk.list_count = count;
    sk.count = 0;
    const float *M = ptr_at(combiner, 0x28);
    const float *inverse = ptr_at(skeleton, 0x28);
    if (count <= 0 || count > MAX_BONES || !plausible(bones) || !M) return 0;
    if (!sk.bind) {
        sk.bind = malloc(sizeof(float) * 16 * MAX_BONES);
        sk.work_m = malloc(sizeof(float) * 16 * MAX_BONES);
        sk.work_l = malloc(sizeof(float) * 16 * MAX_BONES);
        sk.changed = malloc(MAX_BONES);
        if (!sk.bind || !sk.work_m || !sk.work_l || !sk.changed) return 0;
    }
    int k = 0;
    for (int i = 0; i < count; ++i) {
        if (!plausible(bones[i])) return 0;
        int32_t parent, blend;
        memcpy(&parent, (unsigned char *)bones[i] + 0x18, 4);
        memcpy(&blend, (unsigned char *)bones[i] + 0x1c, 4);
        if (parent >= i) return 0; /* the game's order: parents first */
        sk.parent[i] = parent < 0 ? -1 : parent;
        sk.has_bind[i] = 0;
        sk.blend[i] = sk.invk[i] = -1;
        if (blend != -1 && inverse) {
            if (inverse_affine(inverse + 16 * k, sk.bind + 16 * i)) sk.has_bind[i] = 1;
            sk.blend[i] = blend;
            sk.invk[i] = k;
            ++k;
        }
    }
    sk.count = count;
    for (int side = 0; side < 2; ++side) {
        find_arm(bones, count, side, M);
        if (sk.arm[side].ok) finger_hinges(&sk.arm[side], side);
    }
    /* the log: what was found */
    for (int side = 0; side < 2; ++side) {
        const struct arm *a = &sk.arm[side];
        char line[512];
        int n = snprintf(line, sizeof line, "%s arm: ", side ? "Right" : "Left");
        if (!a->ok) {
            snprintf(line + n, sizeof line - n, "not found (no _%c_UpperArm/Forearm/Hand chain)",
                     side ? 'R' : 'L');
        } else {
            n += snprintf(line + n, sizeof line - n, "%s > %s > %s, fingers:",
                          bone_name(bones, a->upper), bone_name(bones, a->fore),
                          bone_name(bones, a->hand));
            for (int f = 0; f < a->nf && n < (int)sizeof line - 48; ++f)
                n += snprintf(line + n, sizeof line - n, " %s(%s,%d joints)", a->finger[f].name,
                              a->finger[f].kind == FINGER_THUMB   ? "thumb"
                              : a->finger[f].kind == FINGER_INDEX ? "trigger"
                                                                  : "grip",
                              a->finger[f].n);
        }
        runtime_vr_logt("hands", "Driver skeleton %p (%d bones, %d with bind pose): %s", skeleton,
                        count, k, line);
    }
    return 1;
}

static void recompute(int count) {
    for (int i = 0; i < count; ++i) {
        const int p = sk.parent[i];
        if (p < 0) memcpy(sk.work_m + 16 * i, sk.work_l + 16 * i, sizeof(M4));
        else mul4(sk.work_l + 16 * i, sk.work_m + 16 * p, sk.work_m + 16 * i);
    }
}

/* the bone gets model matrix m: its local from its parent's (work) model matrix */
static int set_model(int bone, const float *m) {
    const int p = sk.parent[bone];
    M4 l;
    if (p < 0) {
        memcpy(l, m, sizeof l);
    } else {
        M4 inv;
        if (!inverse_affine(sk.work_m + 16 * p, inv)) return 0;
        mul4(m, inv, l);
    }
    if (!finite_n(l, 16)) return 0;
    memcpy(sk.work_l + 16 * bone, l, sizeof l);
    sk.changed[bone] = 1;
    return 1;
}

/* --- posing ----------------------------------------------------------------------------------- */

static float weight[2];
static int64_t last_pose_ms;
static uint32_t poses, clamps[2], skipped;
static int64_t stats_ms;

static int pose_arm(int side, const RuntimeVrHand *h, float w, const RuntimeVrHandsSettings *st,
                    const float *origin, float axis[3][3], float units) {
    const struct arm *a = &sk.arm[side];
    float *M = sk.work_m;
    /* the controller in model space */
    float G[3], A[3][3];
    for (int i = 0; i < 3; ++i)
        G[i] = origin[i] + h->pos[0] * axis[0][i] + h->pos[1] * axis[1][i] + h->pos[2] * axis[2][i];
    for (int k = 0; k < 3; ++k) {
        for (int i = 0; i < 3; ++i)
            A[k][i] = h->rot[0 * 3 + k] * axis[0][i] + h->rot[1 * 3 + k] * axis[1][i] +
                      h->rot[2 * 3 + k] * axis[2][i];
        if (!norm3(A[k])) return 0;
    }
    /* the grip pose (OpenXR): -z through the curled fingers (little finger to index side), +x to
     * the right for both hands, -y from the wrist to the knuckles */
    float fwd_t[3] = {-A[1][0], -A[1][1], -A[1][2]}, side_t[3] = {-A[2][0], -A[2][1], -A[2][2]};
    float n_t[3];
    {
        const float along = dot3(side_t, fwd_t);
        for (int i = 0; i < 3; ++i) side_t[i] -= along * fwd_t[i];
        if (!norm3(side_t)) return 0;
        cross3(fwd_t, side_t, n_t);
    }
    /* palm: right hand -n, left hand +n (see finger_hinges); back of the hand the other way */
    float back[3];
    for (int i = 0; i < 3; ++i) back[i] = side ? n_t[i] : -n_t[i];
    if (st->pitch != 0.0f) { /* + : the hand bends up, towards its back */
        const float r = st->pitch * 3.14159265f / 180.0f, c = cosf(r), s = sinf(r);
        float f2[3], b2[3];
        for (int i = 0; i < 3; ++i) {
            f2[i] = fwd_t[i] * c + back[i] * s;
            b2[i] = back[i] * c - fwd_t[i] * s;
        }
        memcpy(fwd_t, f2, sizeof f2);
        memcpy(back, b2, sizeof b2);
        cross3(fwd_t, side_t, n_t);
    }
    /* the character's own hand: where its wrist sits from the middle of its fist */
    float fwd_a[3], side_a[3], n_a[3];
    const int frame = hand_frame(a, M, fwd_a, side_a, n_a);
    float palm_len = 0.0f;
    if (frame) {
        float k[3] = {0, 0, 0};
        int c = 0;
        for (int i = 0; i < a->nf; ++i) {
            if (a->finger[i].kind == FINGER_THUMB) continue;
            const float *p = M + 16 * a->finger[i].joint[0] + 12;
            k[0] += p[0], k[1] += p[1], k[2] += p[2];
            ++c;
        }
        k[0] /= c, k[1] /= c, k[2] /= c;
        float d[3];
        sub3(k, M + 16 * a->hand + 12, d);
        palm_len = len3(d);
    }
    float T[3];
    for (int i = 0; i < 3; ++i)
        T[i] = G[i] - fwd_t[i] * 0.9f * palm_len + back[i] * 0.35f * palm_len +
               (fwd_t[i] * st->forward + side_t[i] * st->up) * units;
    /* blended with where the animation has the wrist */
    const float *Wa = M + 16 * a->hand + 12;
    for (int i = 0; i < 3; ++i) T[i] = Wa[i] + (T[i] - Wa[i]) * w;

    /* two-bone reach */
    const float *S = M + 16 * a->upper + 12;
    float E[3], W0[3];
    memcpy(E, M + 16 * a->fore + 12, sizeof E);
    memcpy(W0, Wa, sizeof W0);
    float se[3], ew[3], d[3];
    sub3(E, S, se);
    sub3(W0, E, ew);
    sub3(T, S, d);
    const float la = len3(se), lb = len3(ew);
    float dist = len3(d);
    if (!(la > 1e-3f) || !(lb > 1e-3f) || !(dist > 1e-4f)) return 0;
    float dh[3] = {d[0] / dist, d[1] / dist, d[2] / dist};
    const float lo = fabsf(la - lb) + 1e-3f, hi = (la + lb) * 0.999f;
    if (dist > hi) dist = hi, ++clamps[side];
    if (dist < lo) dist = lo;
    /* the elbow bends the way the animation bends it */
    float pole[3];
    {
        const float along = dot3(se, dh);
        for (int i = 0; i < 3; ++i) pole[i] = se[i] - along * dh[i];
        if (!norm3(pole)) {
            const float down[3] = {0, 0, -1};
            const float al = dot3(down, dh);
            for (int i = 0; i < 3; ++i) pole[i] = down[i] - al * dh[i];
            if (!norm3(pole)) return 0;
        }
    }
    float ca = (la * la + dist * dist - lb * lb) / (2 * la * dist);
    ca = fmaxf(-1.0f, fminf(1.0f, ca));
    const float sa = sqrtf(fmaxf(0.0f, 1.0f - ca * ca));
    float E2[3], T2[3];
    for (int i = 0; i < 3; ++i) {
        E2[i] = S[i] + dh[i] * la * ca + pole[i] * la * sa;
        T2[i] = S[i] + dh[i] * dist;
    }
    /* upper arm: turn so the elbow goes to E2 */
    {
        float from[3], to[3];
        sub3(E, S, from);
        sub3(E2, S, to);
        if (!norm3(from) || !norm3(to)) return 0;
        R3 r;
        rot_between(from, to, r);
        M4 m;
        memcpy(m, M + 16 * a->upper, sizeof m);
        turn_rows(m, r);
        if (!set_model(a->upper, m)) return 0;
        recompute(sk.count);
    }
    /* forearm: turn so the wrist goes to T2 */
    {
        float from[3], to[3];
        const float *Ef = M + 16 * a->fore + 12;
        sub3(M + 16 * a->hand + 12, Ef, from);
        sub3(T2, Ef, to);
        if (norm3(from) && norm3(to)) {
            R3 r;
            rot_between(from, to, r);
            M4 m;
            memcpy(m, M + 16 * a->fore, sizeof m);
            turn_rows(m, r);
            if (!set_model(a->fore, m)) return 0;
            recompute(sk.count);
        }
    }
    /* hand: turned like the controller */
    if (frame) {
        float fc[3], sc[3], nc[3];
        if (hand_frame(a, M, fc, sc, nc)) {
            /* D = Gc^T Gt: rows of G are fwd, side, n */
            const float Gc[9] = {fc[0], fc[1], fc[2], sc[0], sc[1], sc[2], nc[0], nc[1], nc[2]};
            const float Gt[9] = {fwd_t[0], fwd_t[1], fwd_t[2], side_t[0], side_t[1], side_t[2],
                                 n_t[0],   n_t[1],   n_t[2]};
            R3 D, Dw;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j)
                    D[i * 3 + j] = Gc[0 * 3 + i] * Gt[0 * 3 + j] + Gc[1 * 3 + i] * Gt[1 * 3 + j] +
                                   Gc[2 * 3 + i] * Gt[2 * 3 + j];
            rot_part(D, w, Dw);
            M4 m;
            memcpy(m, M + 16 * a->hand, sizeof m);
            turn_rows(m, Dw);
            if (set_model(a->hand, m)) recompute(sk.count);
        }
    }
    return 1;
}

static void pose_fingers(int side, const RuntimeVrHand *h, float w) {
    const struct arm *a = &sk.arm[side];
    static const float finger_deg[MAX_JOINTS] = {55, 80, 60, 40};
    static const float thumb_deg[MAX_JOINTS] = {25, 35, 40, 30};
    for (int f = 0; f < a->nf; ++f) {
        const struct finger *fi = &a->finger[f];
        const float curl = fi->kind == FINGER_THUMB   ? h->thumb
                           : fi->kind == FINGER_INDEX ? h->index
                                                      : h->fingers;
        for (int j = 0; j < fi->n; ++j) {
            const int b = fi->joint[j], p = sk.parent[b];
            if (!a->hinge_ok[f][j] || p < 0) continue;
            /* the bind local, bent about the hinge by the curl */
            M4 inv, lb;
            if (!inverse_affine(sk.bind + 16 * p, inv)) continue;
            mul4(sk.bind + 16 * b, inv, lb);
            const float deg = (fi->kind == FINGER_THUMB ? thumb_deg[j] : finger_deg[j]) * curl;
            R3 r;
            rot_axis(a->hinge[f][j], deg * 3.14159265f / 180.0f, r);
            turn_rows(lb, r);
            /* blend from the animation's local by w (rotation), keeping the animation's place
             * and size */
            float *l = sk.work_l + 16 * b;
            float sa[3], sb[3];
            rows_scale(l, sa);
            rows_scale(lb, sb);
            R3 ra, rb;
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 3; ++k) {
                    ra[i * 3 + k] = sa[i] > 1e-6f ? l[i * 4 + k] / sa[i] : 0.0f;
                    rb[i * 3 + k] = sb[i] > 1e-6f ? lb[i * 4 + k] / sb[i] : 0.0f;
                }
            /* delta = ra^-1 rb (row vectors: rb = ra * delta) */
            R3 delta, part;
            for (int i = 0; i < 3; ++i)
                for (int k = 0; k < 3; ++k)
                    delta[i * 3 + k] = ra[0 * 3 + i] * rb[0 * 3 + k] + ra[1 * 3 + i] * rb[1 * 3 + k] +
                                       ra[2 * 3 + i] * rb[2 * 3 + k];
            rot_part(delta, w, part);
            M4 m;
            memcpy(m, l, sizeof m);
            for (int i = 0; i < 3; ++i) {
                float row[3] = {ra[i * 3], ra[i * 3 + 1], ra[i * 3 + 2]};
                for (int k = 0; k < 3; ++k)
                    m[i * 4 + k] = (row[0] * part[k] + row[1] * part[3 + k] + row[2] * part[6 + k]) * sa[i];
            }
            if (!finite_n(m, 16)) continue;
            memcpy(l, m, sizeof m);
            sk.changed[b] = 1;
        }
    }
}

static void pose(void *combiner) {
    RuntimeVrHand hands[2];
    RuntimeVrHandsSettings st;
    float origin[3], axis[3][3], units;
    int64_t seat_ms, in_ms;
    void *seat_combiner;
    lock();
    memcpy(hands, input, sizeof hands);
    in_ms = input_ms;
    st = settings;
    seat_combiner = seat.combiner;
    memcpy(origin, seat.origin, sizeof origin);
    memcpy(axis, seat.axis, sizeof axis);
    units = seat.units;
    seat_ms = seat.ms;
    unlock();
    const int64_t now = now_ms();
    if (last_pose_ms && now - last_pose_ms > 500) weight[0] = weight[1] = 0.0f; /* ease in again */
    const float dt = last_pose_ms ? fminf((float)(now - last_pose_ms) * 0.001f, 0.1f) : 0.0f;
    last_pose_ms = now;
    const int fresh = seat_combiner == combiner && now - seat_ms < 250 && now - in_ms < 250;
    int any = 0;
    for (int s = 0; s < 2; ++s) {
        const float want = fresh && hands[s].valid && (st.arms || st.fingers) ? 1.0f : 0.0f;
        const float step = dt / 0.2f; /* 0.2 s in or out */
        weight[s] = want > weight[s] ? fminf(want, weight[s] + step) : fmaxf(want, weight[s] - step);
        if (weight[s] > 0.0f) any = 1;
    }
    if (!any) {
        snprintf(status, sizeof status, "%s",
                 !fresh ? (now - seat_ms >= 250 ? "not in the seat (the game's arms)"
                                                : "controllers not tracked")
                        : "off");
        return;
    }
    if (!load_skeleton(combiner)) {
        ++skipped;
        snprintf(status, sizeof status, "the driver's skeleton could not be read");
        return;
    }
    const int count = sk.count;
    float *M = ptr_at(combiner, 0x28);
    float *S = ptr_at(combiner, 0x38);
    const float *inverse = ptr_at(sk.skeleton, 0x28);
    if (!plausible(M) || !plausible(S) || !plausible(inverse)) return;
    /* the animation's local matrices from its model-space ones */
    for (int i = 0; i < count; ++i) {
        const int p = sk.parent[i];
        M4 inv;
        if (p < 0) memcpy(sk.work_l + 16 * i, M + 16 * i, sizeof(M4));
        else if (inverse_affine(M + 16 * p, inv)) mul4(M + 16 * i, inv, sk.work_l + 16 * i);
        else {
            ++skipped;
            snprintf(status, sizeof status, "the driver's pose could not be read");
            return;
        }
    }
    memset(sk.changed, 0, (size_t)count);
    recompute(count);
    int posed = 0;
    for (int s = 0; s < 2; ++s) {
        if (weight[s] <= 0.0f || !sk.arm[s].ok) continue;
        if (st.arms && pose_arm(s, &hands[s], weight[s], &st, origin, axis, units)) posed |= 1 << s;
        if (st.fingers) {
            pose_fingers(s, &hands[s], weight[s]);
            posed |= 1 << s;
        }
    }
    if (!posed) {
        snprintf(status, sizeof status, "the driver has no arms the hands know");
        return;
    }
    /* the changed bones and every bone under them: model and skinning matrices, as the job
     * writes them (S[blend] = inverseBind * M) */
    recompute(count);
    int written = 0;
    for (int i = 0; i < count; ++i) {
        const int p = sk.parent[i];
        if (!sk.changed[i] && !(p >= 0 && sk.changed[p])) continue;
        sk.changed[i] = 1;
        if (!finite_n(sk.work_m + 16 * i, 16)) continue;
        memcpy(M + 16 * i, sk.work_m + 16 * i, sizeof(M4));
        if (sk.blend[i] >= 0) mul4(inverse + 16 * sk.invk[i], M + 16 * i, S + 16 * sk.blend[i]);
        ++written;
    }
    if (!written) return;
    ++poses;
    snprintf(status, sizeof status, "%s%s%s", posed == 3 ? "both hands" : posed == 1 ? "left hand" : "right hand",
             st.arms ? ", arms" : "", st.fingers ? ", fingers" : "");
    if (!stats_ms) stats_ms = now;
    if (now - stats_ms >= 10000) {
        runtime_vr_logt("hands",
                        "Last %.0f s: %u poses, arm fully stretched (controller out of reach) "
                        "left %u right %u, skipped %u; weights %.2f %.2f; left %s trigger %.2f "
                        "grip %.2f thumb %.2f, right %s trigger %.2f grip %.2f thumb %.2f",
                        (now - stats_ms) / 1000.0, poses, clamps[0], clamps[1], skipped, weight[0],
                        weight[1], hands[0].valid ? "tracked" : "NOT tracked", hands[0].index,
                        hands[0].fingers, hands[0].thumb, hands[1].valid ? "tracked" : "NOT tracked",
                        hands[1].index, hands[1].fingers, hands[1].thumb);
        stats_ms = now;
        poses = clamps[0] = clamps[1] = skipped = 0;
    }
}

static volatile int posing; /* one pose at a time (the buffers above are shared) */

static uint32_t jobs_seen, jobs_driver;
static int first_driver_job;

static void ABI job_hook(void *job) {
    original_job(job);
    void *combiner = job ? ptr_at(job, 0x18) : NULL;
    __atomic_fetch_add(&jobs_seen, 1, __ATOMIC_RELAXED);
    if (combiner && combiner == __atomic_load_n(&target, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&jobs_driver, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&posing, 1, __ATOMIC_ACQUIRE)) {
            if (!first_driver_job) {
                first_driver_job = 1;
                runtime_vr_logt("hands", "First animation job for the player's driver (combiner %p)",
                                combiner);
            }
            pose(combiner);
            __atomic_store_n(&posing, 0, __ATOMIC_RELEASE);
        }
    }
}

/* --- the outside ------------------------------------------------------------------------------ */

void runtime_vr_hands_set_input(const RuntimeVrHand hands[2]) {
    lock();
    memcpy(input, hands, sizeof input);
    input_ms = now_ms();
    unlock();
}

void runtime_vr_hands_set_settings(const RuntimeVrHandsSettings *s) {
    lock();
    settings = *s;
    unlock();
}

void runtime_vr_hands_status(char *out, size_t size) {
    if (!size) return;
    if (!game) {
        snprintf(out, size, "off (the game's bone code was not where expected)");
        return;
    }
    char copy[sizeof status];
    memcpy(copy, status, sizeof copy);
    copy[sizeof copy - 1] = 0;
    snprintf(out, size, "%s", copy);
}

/* the driver model's world matrix, as the bolt points use it (0xb3b7b5 / 0xb3b904) */
static int model_world(void *model, float out[16]) {
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    void *node = ptr_at(model, 0x20);
    if (plausible(node)) {
        void **vtable = ptr_at(node, 0);
        if (!plausible(vtable)) return 0;
        memcpy(out, identity, sizeof identity);
        ((WorldFn)vtable[0x288 / 8])(node, out);
    } else {
        void *instance = ptr_at(model, 0x28);
        if (!plausible(instance)) return 0;
        memcpy(out, (unsigned char *)instance + 0x30, 64);
    }
    return finite_n(out, 16);
}

void runtime_vr_hands_set_seat(void *model, const float origin[3], const float right[3],
                               const float up[3], const float back[3], float scale) {
    static void *warned;
    static int64_t jobs_ms;
    if (!game) return;
    {
        const int64_t now = now_ms();
        if (!jobs_ms) jobs_ms = now;
        if (now - jobs_ms >= 10000) {
            char copy[sizeof status];
            memcpy(copy, status, sizeof copy);
            copy[sizeof copy - 1] = 0;
            runtime_vr_logt("hands", "Last %.0f s: animation jobs %u, for the player's driver %u; "
                            "hands now: %s", (now - jobs_ms) / 1000.0,
                            __atomic_exchange_n(&jobs_seen, 0, __ATOMIC_RELAXED),
                            __atomic_exchange_n(&jobs_driver, 0, __ATOMIC_RELAXED), copy);
            jobs_ms = now;
        }
    }
    void *combiner = model && plausible(model) ? ptr_at(model, 0x48) : NULL;
    if (combiner && (!plausible(combiner) ||
                     ptr_at(combiner, 0) != (void *)(game + COMBINER_VTABLE))) {
        if (warned != combiner) {
            warned = combiner;
            runtime_vr_logt("hands", "The driver's animation is not the expected kind (combiner "
                            "%p, vtable %p): the game's arms", combiner,
                            plausible(combiner) ? ptr_at(combiner, 0) : NULL);
        }
        combiner = NULL;
    }
    float W[16], inv[16];
    if (!combiner || !model_world(model, W) || !inverse_affine(W, inv)) {
        __atomic_store_n(&target, NULL, __ATOMIC_RELEASE);
        return;
    }
    float o[3], ax[3][3];
    xform_point(origin, inv, o);
    const float *axes[3] = {right, up, back};
    for (int k = 0; k < 3; ++k) {
        const float v[3] = {axes[k][0] * scale, axes[k][1] * scale, axes[k][2] * scale};
        xform_dir(v, inv, ax[k]);
    }
    const float units = scale > 0.0f ? len3(ax[0]) / scale : 1.0f;
    lock();
    seat.combiner = combiner;
    memcpy(seat.origin, o, sizeof o);
    memcpy(seat.axis, ax, sizeof ax);
    seat.units = units;
    seat.ms = now_ms();
    unlock();
    __atomic_store_n(&target, combiner, __ATOMIC_RELEASE);
}

void runtime_vr_hands_start(unsigned char *image, size_t size) {
    /* Havok's animation job: push rbp; mov rbp,rsp; push r15; push r14; push r13; push r12;
     * push rbx; sub rsp,0x28 (17 bytes, moved), then mov r8,[rip+...]; mov rax,[r8];
     * mov [rbp-0x30],rax; mov r14,[rdi+0x18] (the combiner); mov r13,[rdi+0x20];
     * mov r10,[rdi+0x28]; mov r9,[rdi+0x38]; mov r11,[rdi+0x40] */
    static const unsigned char code[] = {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83,
        0xec, 0x28, 0x4c, 0x8b, 0x05, 0x30, 0x0d, 0xe2, 0x01, 0x49, 0x8b, 0x00, 0x48, 0x89, 0x45,
        0xd0, 0x4c, 0x8b, 0x77, 0x18, 0x4c, 0x8b, 0x6f, 0x20, 0x4c, 0x8b, 0x57, 0x28, 0x4c, 0x8b,
        0x4f, 0x38, 0x4c, 0x8b, 0x5f, 0x40};
    /* where the job reads the skinning matrices: mov rdi,[r14+0x38]; shl rsi,6 */
    static const unsigned char skin[] = {0x49, 0x8b, 0x7e, 0x38, 0x48, 0xc1, 0xe6, 0x06};
    /* lea rax,[rip+0x1fc] (the job's address into its table) */
    static const unsigned char table[] = {0x48, 0x8d, 0x05, 0xfc, 0x01, 0x00, 0x00};
    if (!image || size < COMBINER_VTABLE + 0x100 || memcmp(image + MATRICES_JOB, code, sizeof code) ||
        memcmp(image + 0x9e64d4, skin, sizeof skin) || memcmp(image + 0x9e614d, table, sizeof table)) {
        runtime_vr_logt("hands", "VR hands off: unexpected code at %#x (not USA 1.21, or another "
                        "patch there)", MATRICES_JOB);
        return;
    }
    unsigned char *at = image + MATRICES_JOB;
    void *target_fn = (void *)job_hook;
#ifdef _WIN32
    unsigned char *tramp = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!tramp) {
        runtime_vr_logt("hands", "VR hands off: no memory for the hook");
        return;
    }
#else
    unsigned char *tramp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tramp == MAP_FAILED) return;
#endif
    /* the moved prologue, then on into the job (RIP-indirect jumps keep every register) */
    memcpy(tramp, at, JOB_PROLOGUE);
    {
        const void *back = at + JOB_PROLOGUE;
        memcpy(tramp + JOB_PROLOGUE, "\xff\x25\0\0\0\0", 6);
        memcpy(tramp + JOB_PROLOGUE + 6, &back, 8);
    }
#ifdef _WIN32
    DWORD old, ignored;
    if (!VirtualProtect(tramp, 4096, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        runtime_vr_logt("hands", "VR hands off: the hook could not be made");
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), tramp, 4096);
    original_job = (JobFn)tramp;
    if (!VirtualProtect(at, 14, PAGE_EXECUTE_READWRITE, &old)) {
        runtime_vr_logt("hands", "VR hands off: the game's animation job could not be written");
        original_job = NULL;
        return;
    }
    memcpy(at, "\xff\x25\0\0\0\0", 6);
    memcpy(at + 6, &target_fn, 8);
    VirtualProtect(at, 14, old, &ignored); /* the page's own protection back */
    FlushInstructionCache(GetCurrentProcess(), at, 14);
#else
    if (mprotect(tramp, 4096, PROT_READ | PROT_EXEC)) return;
    original_job = (JobFn)tramp;
    memcpy(at, "\xff\x25\0\0\0\0", 6);
    memcpy(at + 6, &target_fn, 8);
#endif
    game = image;
    runtime_vr_logt("hands", "VR hands hook in: the driver's arm, hand and finger bones are posed "
                    "after the game's animation job (%#x)", MATRICES_JOB);
}
