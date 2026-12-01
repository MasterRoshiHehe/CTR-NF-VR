/* CTR NF VR: the VR log, marks and crash recorder.
 *
 * vr\logs\vr.log beside the port (the folder above bin\): "[hh:mm:ss.mmm] [tag] text" in local
 * time, flushed on every line, the previous two sessions kept as vr_prev.log and vr_prev2.log.
 * Every line is also echoed to stderr as "VR: ..." so last_run.log shows it in order with the
 * port's own output. VR_LOG_DIR moves the folder.
 *
 * Marks: one press (F8 now, a controller click once VR input exists) writes a "Mark N:" line with
 * the local time, uptime, what the game is doing and the last five decisions ("why"), which
 * tools/vr/mark_context.py cuts out of the log with the seconds around them.
 *
 * Crash recorder: the port's fatal exception report (src/probe.c fatal_exception) calls
 * runtime_vr_crash, which writes vr\logs\crash.txt with the code, the place as module+offset,
 * registers, code addresses found on the stack and how long ago each VR hook last ran. It uses no
 * heap and takes no lock. At start crash.txt holds a sentinel line; a game that died while the
 * file still says so was killed without an exception (fail-fast). A recorded crash is moved to
 * crash_prev.txt at the next start, as players relaunch before reporting.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "runtime_vr_log.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifndef SACREDFIRE_RELEASE
#define SACREDFIRE_RELEASE "unknown"
#endif
#ifndef VR_BUILD_ID
#define VR_BUILD_ID "local"
#endif

#define VR_LINE 1024
#define WHY_KEEP 5

static FILE *log_file;
static int started;
static unsigned mark_count;
static char state_text[160] = "starting";
static char why_lines[WHY_KEEP][VR_LINE];
static unsigned why_next;
static volatile long long activity_us[VR_ACT_COUNT];
static volatile unsigned long activity_thread[VR_ACT_COUNT];
static const char *const activity_names[VR_ACT_COUNT] = {
    "camera hook", "frame (picture handed to VR)", "OpenXR wait", "OpenXR end frame", "VR input"};

#ifdef _WIN32
static SRWLOCK lock = SRWLOCK_INIT;
static void lock_take(void) { AcquireSRWLockExclusive(&lock); }
static void lock_give(void) { ReleaseSRWLockExclusive(&lock); }
static wchar_t log_dir[MAX_PATH];
static LARGE_INTEGER qpc_freq, qpc_start;
static long long uptime_us(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!qpc_freq.QuadPart) return 0;
    return (long long)((now.QuadPart - qpc_start.QuadPart) * 1000000 / qpc_freq.QuadPart);
}
static unsigned long thread_id(void) { return GetCurrentThreadId(); }
#else
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_take(void) { pthread_mutex_lock(&lock); }
static void lock_give(void) { pthread_mutex_unlock(&lock); }
static char log_dir[4096];
static struct timespec mono_start;
static long long uptime_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)(now.tv_sec - mono_start.tv_sec) * 1000000 + (now.tv_nsec - mono_start.tv_nsec) / 1000;
}
static unsigned long thread_id(void) { return (unsigned long)gettid(); }
#endif

/* "hh:mm:ss.mmm", local time. */
static void stamp(char out[16]) {
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(out, 16, "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
#else
    struct timespec ts;
    struct tm t;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &t);
    snprintf(out, 16, "%02d:%02d:%02d.%03ld", t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000000);
#endif
}
static void local_date_time(char *out, size_t size) {
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(out, size, "%04u-%02u-%02u %02u:%02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
#else
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    strftime(out, size, "%Y-%m-%d %H:%M:%S", &t);
#endif
}

/* Tag: the text before the first ": ", lowercased, spaces as '_' ("Arm IK: ..." -> arm_ik). */
static void tag_of(const char *text, char *tag, size_t size) {
    const char *colon = strstr(text, ": ");
    size_t n = colon ? (size_t)(colon - text) : 0;
    if (!n || n >= size || n > 24) { snprintf(tag, size, "vr"); return; }
    for (size_t i = 0; i < n; ++i) {
        char c = text[i];
        tag[i] = c == ' ' ? '_' : (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    tag[n] = 0;
}

static void write_line(const char *tag, const char *text) {
    char when[16], tagbuf[32];
    if (!tag) { tag_of(text, tagbuf, sizeof tagbuf); tag = tagbuf; }
    stamp(when);
    lock_take();
    if (log_file) {
        fprintf(log_file, "[%s] [%s] %s\n", when, tag, text);
        fflush(log_file);
    }
    lock_give();
    fprintf(stderr, "VR: %s\n", text);
}

void runtime_vr_logt(const char *tag, const char *fmt, ...) {
    char text[VR_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    write_line(tag, text);
}
void runtime_vr_log(const char *fmt, ...) {
    char text[VR_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    write_line(NULL, text);
}
void runtime_vr_why(const char *fmt, ...) {
    char text[VR_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    lock_take();
    snprintf(why_lines[why_next % WHY_KEEP], VR_LINE, "%s", text);
    ++why_next;
    lock_give();
    write_line("why", text);
}
static volatile int in_game;
int runtime_vr_in_game(void) { return __atomic_load_n(&in_game, __ATOMIC_RELAXED); }

void runtime_vr_set_state(const char *state) {
    /* "in <level>" with a level that is not the front end (octane_startscreen, octane_onlinelobby,
     * octane_credits, ...) */
    int game = state && !strncmp(state, "in ", 3) && state[3];
    for (int i = 0; game && i < 6; ++i) {
        const char c = state[3 + i];
        if (c != "octane"[i] && c != "OCTANE"[i]) break;
        if (i == 5) game = 0;
    }
    __atomic_store_n(&in_game, game, __ATOMIC_RELAXED);
    char old[sizeof state_text];
    lock_take();
    snprintf(old, sizeof old, "%s", state_text);
    snprintf(state_text, sizeof state_text, "%s", state ? state : "");
    lock_give();
    if (strcmp(old, state ? state : "")) runtime_vr_logt("state", "Game: %s (was %s)", state ? state : "", old);
}
void runtime_vr_game_output(const void *text, size_t size) {
    static const char loading[] = "LOADING LEVEL: '";
    static char level[96];
    const char *p = (const char *)text;
    if (size < 8 || size > 512) return;
    char line[513];
    memcpy(line, p, size);
    line[size] = 0;
    const char *at = strstr(line, loading);
    if (at) {
        at += sizeof loading - 1;
        const char *end = strchr(at, '\'');
        size_t n = end ? (size_t)(end - at) : strlen(at);
        /* "octane/t111_crash_cove/t111_crash_cove" -> "t111_crash_cove" */
        const char *last = at;
        for (const char *q = at; q < at + n; ++q)
            if (*q == '/') last = q + 1;
        n -= (size_t)(last - at);
        if (n >= sizeof level) n = sizeof level - 1;
        memcpy(level, last, n);
        level[n] = 0;
        char state[160];
        snprintf(state, sizeof state, "loading %s", level);
        runtime_vr_set_state(state);
    } else if (level[0] && strstr(line, "level finished loading")) {
        char state[160];
        snprintf(state, sizeof state, "in %s", level);
        runtime_vr_set_state(state);
    }
}
void runtime_vr_activity(int slot) {
    if (slot < 0 || slot >= VR_ACT_COUNT) return;
    activity_us[slot] = uptime_us();
    activity_thread[slot] = thread_id();
}

void runtime_vr_mark(const char *source) {
    char date[32], state[sizeof state_text], why[WHY_KEEP * (VR_LINE + 4)] = "";
    local_date_time(date, sizeof date);
    lock_take();
    unsigned n = ++mark_count;
    snprintf(state, sizeof state, "%s", state_text);
    size_t used = 0;
    unsigned count = why_next < WHY_KEEP ? why_next : WHY_KEEP;
    for (unsigned i = 0; i < count; ++i) {
        const char *w = why_lines[(why_next - count + i) % WHY_KEEP];
        int k = snprintf(why + used, sizeof why - used, "%s%s", i ? " / " : "", w);
        if (k < 0 || (size_t)k >= sizeof why - used) break;
        used += (size_t)k;
    }
    lock_give();
    long long up = uptime_us();
    runtime_vr_logt("mark", "Mark %u: by %s | local %s | %lld:%02lld into the session | %s | why: %s", n,
                    source ? source : "?", date, up / 60000000, up / 1000000 % 60, state, count ? why : "(none yet)");
#ifdef _WIN32
    MessageBeep(MB_OK);
#endif
}

/* ---- files ---------------------------------------------------------------------------------- */
#ifdef _WIN32
static void path_in(wchar_t *out, const wchar_t *name) { _snwprintf(out, MAX_PATH, L"%ls\\%ls", log_dir, name); out[MAX_PATH - 1] = 0; }
static void make_dirs(const wchar_t *dir) {
    wchar_t buf[MAX_PATH];
    wcsncpy(buf, dir, MAX_PATH - 1);
    buf[MAX_PATH - 1] = 0;
    for (wchar_t *p = buf + 3; *p; ++p)
        if (*p == L'\\') { *p = 0; CreateDirectoryW(buf, NULL); *p = L'\\'; }
    CreateDirectoryW(buf, NULL);
}
static void rotate(const wchar_t *name, const wchar_t *prev, const wchar_t *prev2) {
    wchar_t a[MAX_PATH], b[MAX_PATH], c[MAX_PATH];
    path_in(a, name); path_in(b, prev); path_in(c, prev2);
    MoveFileExW(b, c, MOVEFILE_REPLACE_EXISTING);
    MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
}
static int file_has(const wchar_t *path, const char *needle) {
    char buf[512] = "";
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, needle) != NULL;
}
static void find_log_dir(void) {
    wchar_t env[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"VR_LOG_DIR", env, MAX_PATH);
    if (n && n < MAX_PATH) { wcscpy(log_dir, env); return; }
    wchar_t exe[MAX_PATH];
    n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) { wcscpy(log_dir, L"vr\\logs"); return; }
    for (int up = 0; up < 2; ++up) {   /* ...\bin\sacredfire.exe -> ... */
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash) *slash = 0;
    }
    _snwprintf(log_dir, MAX_PATH, L"%ls\\vr\\logs", exe);
    log_dir[MAX_PATH - 1] = 0;
}
#else
static void path_in(char *out, const char *name) { snprintf(out, sizeof log_dir, "%s/%s", log_dir, name); }
static void make_dirs(const char *dir) {
    char buf[sizeof log_dir];
    snprintf(buf, sizeof buf, "%s", dir);
    for (char *p = buf + 1;; ++p) {
        if (*p == '/' || !*p) {
            char keep = *p;
            *p = 0;
            mkdir(buf, 0755);
            *p = keep;
            if (!keep) break;
        }
    }
}
static void rotate(const char *name, const char *prev, const char *prev2) {
    char a[sizeof log_dir], b[sizeof log_dir], c[sizeof log_dir];
    path_in(a, name); path_in(b, prev); path_in(c, prev2);
    rename(b, c);
    rename(a, b);
}
static void find_log_dir(void) {
    const char *env = getenv("VR_LOG_DIR");
    if (env && *env) { snprintf(log_dir, sizeof log_dir, "%s", env); return; }
    char exe[sizeof log_dir];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) { snprintf(log_dir, sizeof log_dir, "vr/logs"); return; }
    exe[n] = 0;
    for (int up = 0; up < 2; ++up) {
        char *slash = strrchr(exe, '/');
        if (slash) *slash = 0;
    }
    snprintf(log_dir, sizeof log_dir, "%s/vr/logs", exe);
}
#endif

static const char sentinel[] = "session started; no exception recorded yet";

void runtime_vr_log_start(int argc, char **argv) {
    if (started) return;
    started = 1;
#ifdef _WIN32
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&qpc_start);
    find_log_dir();
    make_dirs(log_dir);
    rotate(L"vr.log", L"vr_prev.log", L"vr_prev2.log");
    wchar_t path[MAX_PATH], prev[MAX_PATH];
    path_in(path, L"crash.txt");
    path_in(prev, L"crash_prev.txt");
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && !file_has(path, sentinel))
        MoveFileExW(path, prev, MOVEFILE_REPLACE_EXISTING);
    FILE *c = _wfopen(path, L"wb");
    path_in(path, L"vr.log");
    log_file = _wfopen(path, L"wb");
#else
    clock_gettime(CLOCK_MONOTONIC, &mono_start);
    find_log_dir();
    make_dirs(log_dir);
    rotate("vr.log", "vr_prev.log", "vr_prev2.log");
    char path[sizeof log_dir];
    path_in(path, "crash.txt");
    FILE *c = fopen(path, "wb");
    path_in(path, "vr.log");
    log_file = fopen(path, "wb");
#endif
    char date[32];
    local_date_time(date, sizeof date);
    if (c) {
        fprintf(c, "%s (%s, CTR NF VR %s %s)\n", sentinel, date, SACREDFIRE_RELEASE, VR_BUILD_ID);
        fclose(c);
    }
    runtime_vr_logt("session", "Session: CTR NF VR on OCTR %s, build %s, started %s", SACREDFIRE_RELEASE, VR_BUILD_ID, date);
#ifdef _WIN32
    char exe[MAX_PATH] = "?";
    GetModuleFileNameA(NULL, exe, sizeof exe);
    OSVERSIONINFOW os;
    memset(&os, 0, sizeof os);
    os.dwOSVersionInfoSize = sizeof os;
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    RtlGetVersionFn get = (RtlGetVersionFn)(void (*)(void))GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    if (get) get(&os);
    runtime_vr_logt("session", "Session: exe %s, process %lu, Windows %lu.%lu build %lu", exe, GetCurrentProcessId(),
                    os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber);
#endif
    char args[VR_LINE] = "";
    size_t used = 0;
    for (int i = 1; i < argc && used < sizeof args - 1; ++i) {
        int k = snprintf(args + used, sizeof args - used, "%s%s", i > 1 ? " " : "", argv[i]);
        if (k < 0) break;
        used += (size_t)k;
    }
    runtime_vr_logt("session", "Session: arguments: %s", used ? args : "(none)");
    runtime_vr_logt("session", "Session: marks with F8 (a beep confirms); crash report goes to vr\\logs\\crash.txt");
}

/* ---- crash recorder ------------------------------------------------------------------------- */
#ifdef _WIN32
static void crash_put(HANDLE f, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof buf) n = (int)sizeof buf - 1;
    DWORD wrote;
    WriteFile(f, buf, (DWORD)n, &wrote, NULL);
}
static int readable(uintptr_t address, size_t size) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery((void *)address, &m, sizeof m) || m.State != MEM_COMMIT) return 0;
    if (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
    return address + size <= (uintptr_t)m.BaseAddress + m.RegionSize;
}
static int executable(uintptr_t address) {
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery((void *)address, &m, sizeof m) || m.State != MEM_COMMIT) return 0;
    return (m.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
static volatile LONG crash_count;

void runtime_vr_crash(void *exception_pointers, VrDescribeAddress describe) {
    if (InterlockedIncrement(&crash_count) > 1) return;
    EXCEPTION_POINTERS *info = (EXCEPTION_POINTERS *)exception_pointers;
    const EXCEPTION_RECORD *r = info->ExceptionRecord;
    const CONTEXT *c = info->ContextRecord;
    wchar_t path[MAX_PATH];
    path_in(path, L"crash.txt");
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char where[MAX_PATH + 96];
    describe(where, sizeof where, (uintptr_t)c->Rip);
    long long up = uptime_us();
    crash_put(f, "CTR NF VR crash report, OCTR %s, build %s\r\n", SACREDFIRE_RELEASE, VR_BUILD_ID);
    crash_put(f, "Local %04u-%02u-%02u %02u:%02u:%02u, %lld.%03lld s into the session, thread %lu\r\n", t.wYear,
              t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, up / 1000000, up / 1000 % 1000, GetCurrentThreadId());
    crash_put(f, "Exception 0x%08lx at %s\r\n", r->ExceptionCode, where);
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        crash_put(f, "  %s of address %p\r\n",
                  r->ExceptionInformation[0] == 1 ? "write" : r->ExceptionInformation[0] == 8 ? "execute" : "read",
                  (void *)r->ExceptionInformation[1]);
    crash_put(f, "Game state: %s\r\n", state_text);
    crash_put(f, "Last VR activity:\r\n");
    for (int i = 0; i < VR_ACT_COUNT; ++i) {
        if (!activity_us[i]) crash_put(f, "  %s: never ran\r\n", activity_names[i]);
        else crash_put(f, "  %s: %lld ms ago (thread %lu)\r\n", activity_names[i], (up - activity_us[i]) / 1000, activity_thread[i]);
    }
    static const char *const names[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                          "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    const DWORD64 regs[16] = {c->Rax, c->Rcx, c->Rdx, c->Rbx, c->Rsp, c->Rbp, c->Rsi, c->Rdi,
                              c->R8,  c->R9,  c->R10, c->R11, c->R12, c->R13, c->R14, c->R15};
    crash_put(f, "Registers:\r\n");
    for (int i = 0; i < 16; ++i) {
        char what[MAX_PATH + 96] = "";
        if (executable((uintptr_t)regs[i])) describe(what, sizeof what, (uintptr_t)regs[i]);
        crash_put(f, "  %-3s %016llx %s\r\n", names[i], (unsigned long long)regs[i], what);
    }
    crash_put(f, "  rip %016llx %s\r\n", (unsigned long long)c->Rip, where);
    /* Memory around registers that point at readable data: 64 bytes before and after. */
    crash_put(f, "Memory around pointers (hex):\r\n");
    for (int i = 0; i < 16; ++i) {
        uintptr_t a = (uintptr_t)regs[i];
        if (a < 0x10000 || executable(a) || !readable(a - 64, 128)) continue;
        const unsigned char *p = (const unsigned char *)(a - 64);
        crash_put(f, "  %s-64:", names[i]);
        for (int k = 0; k < 128; ++k) crash_put(f, "%s%02x", k == 64 ? " | " : " ", p[k]);
        crash_put(f, "\r\n");
    }
    /* Code addresses on the stack (callers, newest first). */
    crash_put(f, "Code addresses on the stack:\r\n");
    uintptr_t sp = (uintptr_t)c->Rsp;
    int shown = 0;
    for (int i = 0; i < 2048 && shown < 40; ++i) {
        uintptr_t slot = sp + (uintptr_t)i * 8;
        if (!readable(slot, 8)) break;
        uintptr_t v = *(const uintptr_t *)slot;
        if (v < 0x10000 || !executable(v)) continue;
        char what[MAX_PATH + 96];
        describe(what, sizeof what, v);
        crash_put(f, "  rsp+0x%04x %s\r\n", i * 8, what);
        ++shown;
    }
    crash_put(f, "Last decisions (why):\r\n");
    unsigned count = why_next < WHY_KEEP ? why_next : WHY_KEEP;
    for (unsigned i = 0; i < count; ++i) crash_put(f, "  %s\r\n", why_lines[(why_next - count + i) % WHY_KEEP]);
    FlushFileBuffers(f);
    CloseHandle(f);
    /* The log line too, unless another thread holds the log (then the file is enough). */
    if (TryAcquireSRWLockExclusive(&lock)) {
        if (log_file) {
            char when[16];
            stamp(when);
            fprintf(log_file, "[%s] [crash] Crash: exception 0x%08lx at %s; details in crash.txt\n", when, r->ExceptionCode, where);
            fflush(log_file);
        }
        ReleaseSRWLockExclusive(&lock);
    }
}
#else
void runtime_vr_crash(void *exception_pointers, VrDescribeAddress describe) {
    (void)exception_pointers;
    (void)describe;
}
#endif
