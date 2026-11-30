// Windows functions first needed by a Unity IL2CPP game (Ori and the Will of the Wisps: UnityPlayer.dll and
// GameAssembly.dll), grouped by DLL. Where a feature has no use on the Mac (raw HID, IME, the event log, the
// certificate store, recording devices), the function fails the way Windows does when the feature is absent,
// and the engine takes its fallback.
#include "rt.h"
#include "handles.h"
#include "game.h"
#include <pthread.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <CommonCrypto/CommonDigest.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"   // CC_MD5: CALG_MD5 is what the game asks for

void *rt_heap_alloc(size_t n, int zero);   // kernel32.c (LocalAlloc's heap)
void I_kernel32_dll_GetTimeZoneInformation(CPU *c);
void I_kernel32_dll_GetSystemInfo(CPU *c);
void I_kernel32_dll_GetLocaleInfoA(CPU *c);
void I_kernel32_dll_GetModuleFileNameW(CPU *c);
void I_kernel32_dll_GetDiskFreeSpaceExA(CPU *c);
void I_kernel32_dll_CreateFileMappingA(CPU *c);
void I_kernel32_dll_SetEvent(CPU *c);
void I_kernel32_dll_ReleaseMutex(CPU *c);
void I_kernel32_dll_ReleaseSemaphore(CPU *c);
void I_kernel32_dll_ExitThread(CPU *c);
void I_kernel32_dll_FormatMessageA(CPU *c);
void I_user32_dll_SystemParametersInfoA(CPU *c);

// ---------------- helpers ----------------
// a UTF-8 string into a guest wide buffer of n characters; the length without the NUL, or 0 when it does not fit
static uint32_t put_w(uint64_t buf, uint32_t n, const char *s) {
    uint16_t *w = utf8_to_w16(s); uint32_t len = (uint32_t)w16len(w);
    if (!buf || n <= len) { free(w); return 0; }
    memcpy(PTR(buf), w, 2 * (len + 1)); free(w);
    return len;
}
static char *w_str(uint64_t p) { return p ? w16_to_utf8(PTR(p)) : NULL; }
// SYSTEMTIME: wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds
static void put_systime(uint64_t p, const struct tm *t, uint32_t ms) {
    wr16(p, (uint16_t)(t->tm_year + 1900)); wr16(p + 2, (uint16_t)(t->tm_mon + 1)); wr16(p + 4, (uint16_t)t->tm_wday);
    wr16(p + 6, (uint16_t)t->tm_mday); wr16(p + 8, (uint16_t)t->tm_hour); wr16(p + 10, (uint16_t)t->tm_min);
    wr16(p + 12, (uint16_t)t->tm_sec); wr16(p + 14, (uint16_t)ms);
}
// a guest thread for a callback the system makes (wait and timer callbacks): its own CPU and guest stack
static CPU *callback_cpu(void) {
    rt_thread_signals();
    CPU *cpu = cpu_new(1u << 20);
    rt_set_cur(cpu);
    return cpu;
}

// ================================ kernel32 ================================
// ---- time ----
void I_kernel32_dll_GetLocalTime(CPU *c) {
    struct timeval tv; gettimeofday(&tv, NULL); struct tm tm; time_t s = tv.tv_sec; localtime_r(&s, &tm);
    put_systime(A0, &tm, (uint32_t)(tv.tv_usec / 1000));
}
void I_kernel32_dll_GetSystemTime(CPU *c) {
    struct timeval tv; gettimeofday(&tv, NULL); struct tm tm; time_t s = tv.tv_sec; gmtime_r(&s, &tm);
    put_systime(A0, &tm, (uint32_t)(tv.tv_usec / 1000));
}
// GetSystemTimes(*idle, *kernel, *user): not measured
void I_kernel32_dll_GetSystemTimes(CPU *c) { if (A0) wr64(A0, 0); if (A1) wr64(A1, 0); if (A2) wr64(A2, 0); RET(1); }
// DYNAMIC_TIME_ZONE_INFORMATION: the TIME_ZONE_INFORMATION (172 bytes), then TimeZoneKeyName[128] and
// DynamicDaylightTimeDisabled
void I_kernel32_dll_GetDynamicTimeZoneInformation(CPU *c) {
    uint64_t p = A0; memset(PTR(p + 172), 0, 260);
    I_kernel32_dll_GetTimeZoneInformation(c);
}

// ---- environment, names, locale ----
static size_t expand_env(const char *src, char *out, size_t cap) {
    size_t n = 0;
    for (const char *p = src; *p; ) {
        const char *e = *p == '%' ? strchr(p + 1, '%') : NULL;
        if (e && e > p + 1) {
            char name[256]; size_t k = (size_t)(e - p - 1); if (k >= sizeof name) k = sizeof name - 1;
            memcpy(name, p + 1, k); name[k] = 0;
            const char *v = rt_guest_env(name);
            if (v) { for (; *v; v++) { if (n + 1 < cap) out[n] = *v; n++; } p = e + 1; continue; }
        }
        if (n + 1 < cap) out[n] = *p;
        n++; p++;
    }
    if (cap) out[n < cap ? n : cap - 1] = 0;
    return n;
}
// ExpandEnvironmentStrings(src, dst, size): the characters needed, NUL included
void I_kernel32_dll_ExpandEnvironmentStringsA(CPU *c) {
    char out[8192]; size_t n = expand_env(PTR(A0), out, sizeof out);
    if (A1 && A2 > n) memcpy(PTR(A1), out, n + 1);
    RET(n + 1);
}
void I_kernel32_dll_ExpandEnvironmentStringsW(CPU *c) {
    char *s = w_str(A0), out[8192]; expand_env(s ? s : "", out, sizeof out); free(s);
    uint16_t *w = utf8_to_w16(out); size_t n = w16len(w);
    if (A1 && A2 > n) memcpy(PTR(A1), w, 2 * (n + 1));
    free(w); RET(n + 1);
}
// GetComputerNameW(buf, *size): the size without the NUL; too small: the size needed, ERROR_BUFFER_OVERFLOW
void I_kernel32_dll_GetComputerNameW(CPU *c) {
    const char *name = rt_game.computer_name ? rt_game.computer_name : "MAC";
    uint32_t len = put_w(A0, rd32(A1), name);
    if (!len) { wr32(A1, (uint32_t)strlen(name) + 1); set_last_error(111); RET(0); return; }
    wr32(A1, len); RET(1);
}
void I_kernel32_dll_GetThreadLocale(CPU *c) { RET(0x409); }
void I_kernel32_dll_IsValidLocale(CPU *c) { RET(1); }
// GetLocaleInfoW(lcid, type, buf, n): GetLocaleInfoA's values, in characters
void I_kernel32_dll_GetLocaleInfoW(CPU *c) {
    uint64_t buf = A2; int n = (int)A3; char tmp[128];
    c->r8 = G(tmp); c->r9 = sizeof tmp;
    I_kernel32_dll_GetLocaleInfoA(c);
    int len = (int)c->rax;
    if (!len || !n) return;   // the A version has the count (NUL included) or the error
    if (n < len) { set_last_error(122); RET(0); return; }
    put_w(buf, (uint32_t)n, tmp); RET(len);
}
// EnumSystemLocalesW(proc, flags): one locale, en-US
void I_kernel32_dll_EnumSystemLocalesW(CPU *c) {
    static const uint16_t name[] = { '0', '0', '0', '0', '0', '4', '0', '9', 0 };
    uint64_t a[1] = { G(name) };
    guest_call(c, A0, 1, a);
    RET(1);
}

// ---- system ----
void I_kernel32_dll_GetNativeSystemInfo(CPU *c) { I_kernel32_dll_GetSystemInfo(c); }
void I_kernel32_dll_GetNumaHighestNodeNumber(CPU *c) { if (A0) wr32(A0, 0); RET(1); }
// SYSTEM_POWER_STATUS: on mains, no battery
void I_kernel32_dll_GetSystemPowerStatus(CPU *c) {
    uint64_t p = A0; wr8(p, 1); wr8(p + 1, 128); wr8(p + 2, 255); wr8(p + 3, 0);
    wr32(p + 4, 0xFFFFFFFFu); wr32(p + 8, 0xFFFFFFFFu); RET(1);
}
// HeapQueryInformation(heap, class, buf, len, *ret): HeapCompatibilityInformation (0) is the low-fragmentation heap
void I_kernel32_dll_HeapQueryInformation(CPU *c) {
    if ((uint32_t)A1 == 0 && A2 && A3 >= 4) { wr32(A2, 2); if (AN(4)) wr64(AN(4), 4); RET(1); return; }
    set_last_error(87); RET(0);
}
// K32GetProcessImageFileNameW(process, buf, size): the executable's path, as GetModuleFileNameW has it
void I_kernel32_dll_K32GetProcessImageFileNameW(CPU *c) { c->rcx = 0; c->rdx = A1; c->r8 = A2; I_kernel32_dll_GetModuleFileNameW(c); }
void I_kernel32_dll_GetExitCodeProcess(CPU *c) { if (A1) wr32(A1, 259); RET(1); }   // STILL_ACTIVE: there is no child process
void I_kernel32_dll_DebugBreak(CPU *c) { rt_log("[win32] DebugBreak from 0x%llx (ignored)\n", (unsigned long long)rd64(c->rsp)); }
void I_kernel32_dll_SetHandleInformation(CPU *c) { RET(1); }
// ReadProcessMemory(process, address, buf, size, *read): this process only
void I_kernel32_dll_ReadProcessMemory(CPU *c) {
    if (A0 != ~0ull) { set_last_error(5); RET(0); return; }
    memcpy(PTR(A2), PTR(A1), (size_t)A3);
    if (AN(4)) wr64(AN(4), A3);
    RET(1);
}
// RtlCaptureStackBackTrace(skip, count, frames, *hash): no frames (the engine's crash reporter makes do)
void I_kernel32_dll_RtlCaptureStackBackTrace(CPU *c) { if (AN(3) || A3) { if (A3) wr32(A3, 0); } RET(0); }
void I_kernel32_dll_FreeLibraryAndExitThread(CPU *c) { c->rcx = A1; I_kernel32_dll_ExitThread(c); }
// Toolhelp snapshots: none (INVALID_HANDLE_VALUE)
void I_kernel32_dll_CreateToolhelp32Snapshot(CPU *c) { set_last_error(50); RET(~0ull); }
void I_kernel32_dll_Module32First(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Module32Next(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Thread32First(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Thread32Next(CPU *c) { set_last_error(18); RET(0); }

// ---- console: there is none ----
void I_kernel32_dll_SetConsoleCtrlHandler(CPU *c) { RET(1); }
void I_kernel32_dll_SetConsoleMode(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_FlushConsoleInputBuffer(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_ReadConsoleInputW(CPU *c) { set_last_error(6); RET(0); }

// ---- messages ----
// FormatMessageW: FormatMessageA's text, wide (FORMAT_MESSAGE_FROM_STRING's source is wide here)
void I_kernel32_dll_FormatMessageW(CPU *c) {
    uint32_t flags = (uint32_t)A0, id = (uint32_t)A2, size = (uint32_t)AN(5); uint64_t buf = AN(4);
    char text[256];
    if (flags & 0x800) { set_last_error(317); RET(0); return; }
    if (flags & 0x400) { char *s = w_str(A1); snprintf(text, sizeof text, "%s", s ? s : ""); free(s); }
    else snprintf(text, sizeof text, id == 0 ? "The operation completed successfully.\r\n" : "Error %u.\r\n", id);
    uint16_t *w = utf8_to_w16(text); size_t n = w16len(w);
    if (flags & 0x100) {
        size_t cap = n + 1 > size ? n + 1 : size;
        uint16_t *p = rt_heap_alloc(2 * cap, 0);
        if (!p) { free(w); set_last_error(8); RET(0); return; }
        memcpy(p, w, 2 * (n + 1)); wr64(buf, G(p));
    } else {
        if (!buf || size <= n) { free(w); set_last_error(122); RET(0); return; }
        memcpy(PTR(buf), w, 2 * (n + 1));
    }
    free(w); RET(n);
}

// ---- files ----
void I_kernel32_dll_GetDiskFreeSpaceExW(CPU *c) { char *s = w_str(A0); c->rcx = G(s); I_kernel32_dll_GetDiskFreeSpaceExA(c); free(s); }
// GetLongPathNameW(src, dst, n): paths are already long
void I_kernel32_dll_GetLongPathNameW(CPU *c) {
    size_t n = w16len(PTR(A0));
    if (!A1 || A2 <= n) { RET(n + 1); return; }
    memmove(PTR(A1), PTR(A0), 2 * (n + 1)); RET(n);
}
// GetTempFileNameW(dir, prefix, unique, out): <dir>\<prefix(3)><hex>.tmp; with unique 0 the file is created
void I_kernel32_dll_GetTempFileNameW(CPU *c) {
    char *dir = w_str(A0), *pre = w_str(A1); char name[1024]; uint32_t u = (uint32_t)A2;
    for (int tries = 0; tries < 64; tries++) {
        uint32_t v = u ? u : (arc4random() & 0xFFFF) | 1;
        size_t dl = strlen(dir);
        snprintf(name, sizeof name, "%s%s%.3s%X.tmp", dir, dl && dir[dl - 1] != '\\' ? "\\" : "", pre ? pre : "", v);
        if (u) { u = v; break; }
        char *h = rt_host_path(name);
        int fd = h ? open(h, O_CREAT | O_EXCL | O_WRONLY, 0644) : -1;
        free(h);
        if (fd >= 0) { close(fd); u = v; break; }
    }
    put_w(A3, 260, name); free(dir); free(pre);
    RET(u);
}
// ReplaceFileW(replaced, replacement, backup, flags, ...): the replacement takes the replaced file's name
void I_kernel32_dll_ReplaceFileW(CPU *c) {
    char *a = w_str(A0), *b = w_str(A1); char *ha = a ? rt_host_path(a) : NULL, *hb = b ? rt_host_path(b) : NULL;
    int ok = ha && hb && !rename(hb, ha);
    if (!ok) set_last_error(1176);   // ERROR_UNABLE_TO_MOVE_REPLACEMENT
    free(a); free(b); free(ha); free(hb); RET(ok);
}
// SetFileTime(file, *creation, *access, *write): access and write times; creation cannot be set
void I_kernel32_dll_SetFileTime(CPU *c) {
    HObj *o = h_get(A0);
    if (!o || o->type != HT_FILE) { set_last_error(6); RET(0); return; }
    struct timespec ts[2] = { { 0, UTIME_OMIT }, { 0, UTIME_OMIT } };
    for (int i = 0; i < 2; i++) {
        uint64_t p = i ? A3 : A2; if (!p) continue;
        uint64_t ft = rd64(p); if (!ft || ft == ~0ull) continue;
        uint64_t t = ft - 116444736000000000ull;   // 100 ns since 1601 -> since 1970
        ts[i].tv_sec = (time_t)(t / 10000000ull); ts[i].tv_nsec = (long)(t % 10000000ull) * 100;
    }
    RET(futimens(o->fd, ts) == 0);
}
// CreatePipe(*read, *write, attributes, size): a host pipe, as two file handles
static void pipe_close(HObj *o) { if (o->fd > 2) close(o->fd); }
static uint64_t fd_handle(int fd) {
    HObj *o = h_alloc(HT_FILE); o->fd = fd; o->name = strdup("pipe"); o->close = pipe_close;
    return h_new(o);
}
void I_kernel32_dll_CreatePipe(CPU *c) {
    int fds[2];
    if (pipe(fds)) { set_last_error(8); RET(0); return; }
    wr64(A0, fd_handle(fds[0])); wr64(A1, fd_handle(fds[1])); RET(1);
}
void I_kernel32_dll_CreateFileMappingW(CPU *c) {
    char *name = w_str(AN(5));
    uint64_t save = rd64(c->rsp + 8 + 8 * 5);
    wr64(c->rsp + 8 + 8 * 5, G(name));   // the A version reads the name argument from the stack
    I_kernel32_dll_CreateFileMappingA(c);
    wr64(c->rsp + 8 + 8 * 5, save);
    free(name);
}

// ---- synchronization ----
void I_kernel32_dll_OpenEventA(CPU *c) { set_last_error(2); RET(0); }   // named events are not shared here
void I_kernel32_dll_QueryDepthSList(CPU *c) { RET(rd16(A0 + 8)); }
void I_kernel32_dll_QueueUserAPC(CPU *c) { RET(1); }   // no alertable waits: the call is never delivered
// SignalObjectAndWait(signal, wait, ms, alertable)
void I_kernel32_dll_SignalObjectAndWait(CPU *c) {
    uint64_t sig = A0, w = A1; uint32_t ms = (uint32_t)A2;
    HObj *o = h_get(sig);
    if (!o) { set_last_error(6); RET(0xFFFFFFFFu); return; }
    c->rcx = sig;
    if (o->type == HT_MUTEX) I_kernel32_dll_ReleaseMutex(c);
    else if (o->type == HT_SEMAPHORE) { c->rdx = 1; c->r8 = 0; I_kernel32_dll_ReleaseSemaphore(c); }
    else I_kernel32_dll_SetEvent(c);
    RET(h_wait(1, &w, 0, ms));
}

// ---- thread pool waits: RegisterWaitForSingleObject(*handle, object, callback, context, ms, flags) ----
// One host thread per registration, waiting on the object and calling callback(context, timedOut) in a guest
// context of its own. WT_EXECUTEONLYONCE (8) ends it after the first call; UnregisterWait(Ex) ends it.
typedef struct { uint64_t obj, cb, ctx; uint32_t ms, once; atomic_int stop; } PoolWait;
static void *pool_wait_main(void *p) {
    PoolWait *pw = p; CPU *cpu = callback_cpu();
    while (!atomic_load(&pw->stop)) {
        uint32_t r = h_wait(1, &pw->obj, 0, pw->ms == 0xFFFFFFFFu ? 250 : pw->ms);
        if (atomic_load(&pw->stop)) break;
        if (r == 258 && pw->ms == 0xFFFFFFFFu) continue;   // INFINITE: waited in slices to see stop
        uint64_t a[2] = { pw->ctx, r == 258 };
        guest_call(cpu, pw->cb, 2, a);
        if (pw->once) break;
    }
    return NULL;
}
void I_kernel32_dll_RegisterWaitForSingleObject(CPU *c) {
    PoolWait *pw = calloc(1, sizeof *pw);
    pw->obj = A1; pw->cb = A2; pw->ctx = A3; pw->ms = (uint32_t)AN(4); pw->once = (AN(5) & 8) != 0;
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 8u << 20);
    if (pthread_create(&t, &at, pool_wait_main, pw)) { free(pw); set_last_error(8); RET(0); return; }
    wr64(A0, G(pw)); RET(1);
}
void I_kernel32_dll_UnregisterWait(CPU *c) { if (A0) atomic_store(&((PoolWait *)PTR(A0))->stop, 1); RET(1); }
void I_kernel32_dll_UnregisterWaitEx(CPU *c) { if (A0) atomic_store(&((PoolWait *)PTR(A0))->stop, 1); RET(1); }

// ---- thread pool work: CreateThreadpoolWork(callback, context, environment) ----
// One host thread per work object runs callback(instance, context, work) once per SubmitThreadpoolWork, in order
// (Windows may run them in parallel; nothing seen so far relies on that). WaitForThreadpoolWorkCallbacks waits
// until the submitted calls are done (or drops the ones not started when asked to cancel).
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; uint64_t cb, ctx; int pending, running, closed; } PoolWork;
static void *pool_work_main(void *p) {
    PoolWork *w = p; CPU *cpu = callback_cpu();
    pthread_mutex_lock(&w->mu);
    for (;;) {
        while (!w->pending && !w->closed) pthread_cond_wait(&w->cv, &w->mu);
        if (!w->pending && w->closed) break;
        w->pending--; w->running = 1;
        pthread_mutex_unlock(&w->mu);
        uint64_t a[3] = { 0, w->ctx, G(w) };
        guest_call(cpu, w->cb, 3, a);
        pthread_mutex_lock(&w->mu);
        w->running = 0; pthread_cond_broadcast(&w->cv);
    }
    pthread_mutex_unlock(&w->mu);
    pthread_mutex_destroy(&w->mu); pthread_cond_destroy(&w->cv); free(w);
    return NULL;
}
void I_kernel32_dll_CreateThreadpoolWork(CPU *c) {
    PoolWork *w = calloc(1, sizeof *w);
    pthread_mutex_init(&w->mu, NULL); pthread_cond_init(&w->cv, NULL);
    w->cb = A0; w->ctx = A1;
    pthread_t t; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 8u << 20);
    if (pthread_create(&t, &at, pool_work_main, w)) { free(w); set_last_error(8); RET(0); return; }
    RET(G(w));
}
void I_kernel32_dll_SubmitThreadpoolWork(CPU *c) {
    PoolWork *w = PTR(A0); if (!w) return;
    pthread_mutex_lock(&w->mu); w->pending++; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->mu);
}
void I_kernel32_dll_WaitForThreadpoolWorkCallbacks(CPU *c) {   // (work, cancelPending)
    PoolWork *w = PTR(A0); if (!w) return;
    pthread_mutex_lock(&w->mu);
    if ((uint32_t)A1) w->pending = 0;
    while (w->pending || w->running) pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
}
void I_kernel32_dll_CloseThreadpoolWork(CPU *c) {   // the object goes once its submitted calls are done
    PoolWork *w = PTR(A0); if (!w) return;
    pthread_mutex_lock(&w->mu); w->closed = 1; pthread_cond_broadcast(&w->cv); pthread_mutex_unlock(&w->mu);
}

// ---- timer queues: CreateTimerQueueTimer(*timer, queue, callback, param, due, period, flags) ----
// One host thread per timer: callback(param, TRUE) after `due` ms, then every `period` ms (0: once).
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; uint64_t cb, param; uint32_t due, period; int stop, changed; } QTimer;
static void *qtimer_main(void *p) {
    QTimer *t = p; CPU *cpu = callback_cpu();
    pthread_mutex_lock(&t->mu);
    uint32_t wait = t->due;
    for (;;) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += wait / 1000; ts.tv_nsec += (long)(wait % 1000) * 1000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        int r = 0;
        while (!t->stop && !t->changed && r != ETIMEDOUT) r = pthread_cond_timedwait(&t->cv, &t->mu, &ts);
        if (t->stop) break;
        if (t->changed) { t->changed = 0; wait = t->due; continue; }
        pthread_mutex_unlock(&t->mu);
        uint64_t a[2] = { t->param, 1 };
        guest_call(cpu, t->cb, 2, a);
        pthread_mutex_lock(&t->mu);
        if (!t->period) { while (!t->stop && !t->changed) pthread_cond_wait(&t->cv, &t->mu); if (t->stop) break; t->changed = 0; wait = t->due; continue; }
        wait = t->period;
    }
    pthread_mutex_unlock(&t->mu);
    return NULL;
}
void I_kernel32_dll_CreateTimerQueue(CPU *c) { RET(0x7151); }   // one queue for all; its handle is only a token
void I_kernel32_dll_CreateTimerQueueTimer(CPU *c) {
    QTimer *t = calloc(1, sizeof *t);
    pthread_mutex_init(&t->mu, NULL); pthread_cond_init(&t->cv, NULL);
    t->cb = A2; t->param = A3; t->due = (uint32_t)AN(4); t->period = (uint32_t)AN(5);
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 8u << 20);
    if (pthread_create(&th, &at, qtimer_main, t)) { free(t); set_last_error(8); RET(0); return; }
    wr64(A0, G(t)); RET(1);
}
// ChangeTimerQueueTimer(queue, timer, due, period)
void I_kernel32_dll_ChangeTimerQueueTimer(CPU *c) {
    QTimer *t = PTR(A1); if (!t) { RET(0); return; }
    pthread_mutex_lock(&t->mu); t->due = (uint32_t)A2; t->period = (uint32_t)A3; t->changed = 1; pthread_cond_signal(&t->cv); pthread_mutex_unlock(&t->mu);
    RET(1);
}
// DeleteTimerQueueTimer(queue, timer, completionEvent): the timer stops (its thread ends after a running callback)
void I_kernel32_dll_DeleteTimerQueueTimer(CPU *c) {
    QTimer *t = PTR(A1); if (!t) { RET(0); return; }
    pthread_mutex_lock(&t->mu); t->stop = 1; pthread_cond_signal(&t->cv); pthread_mutex_unlock(&t->mu);
    RET(1);
}

// ---- I/O completion ports: a queue of completion packets ----
typedef struct Packet { uint32_t bytes; uint64_t key, ov; struct Packet *next; } Packet;
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; Packet *head, *tail; } Port;
static void port_close(HObj *o) { (void)o; }   // threads may still be waiting on it: kept
// CreateIoCompletionPort(file, port, key, threads): a new port, or the existing one for a file association
void I_kernel32_dll_CreateIoCompletionPort(CPU *c) {
    if (A1) { RET(A1); return; }
    Port *p = calloc(1, sizeof *p); pthread_mutex_init(&p->mu, NULL); pthread_cond_init(&p->cv, NULL);
    HObj *o = h_alloc(HT_OTHER); o->data = p; o->close = port_close;
    RET(h_new(o));
}
static Port *port_of(uint64_t h) { HObj *o = h_get(h); return o && o->close == port_close ? o->data : NULL; }
// PostQueuedCompletionStatus(port, bytes, key, overlapped)
void I_kernel32_dll_PostQueuedCompletionStatus(CPU *c) {
    Port *p = port_of(A0); if (!p) { set_last_error(6); RET(0); return; }
    Packet *k = calloc(1, sizeof *k); k->bytes = (uint32_t)A1; k->key = A2; k->ov = A3;
    pthread_mutex_lock(&p->mu);
    if (p->tail) p->tail->next = k; else p->head = k;
    p->tail = k; pthread_cond_signal(&p->cv); pthread_mutex_unlock(&p->mu);
    RET(1);
}
// GetQueuedCompletionStatus(port, *bytes, *key, *overlapped, ms)
void I_kernel32_dll_GetQueuedCompletionStatus(CPU *c) {
    Port *p = port_of(A0); uint32_t ms = (uint32_t)AN(4);
    if (!p) { set_last_error(6); RET(0); return; }
    pthread_mutex_lock(&p->mu);
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    int r = 0;
    while (!p->head && r != ETIMEDOUT) r = ms == 0xFFFFFFFFu ? pthread_cond_wait(&p->cv, &p->mu) : pthread_cond_timedwait(&p->cv, &p->mu, &ts);
    Packet *k = p->head;
    if (k) { p->head = k->next; if (!p->head) p->tail = NULL; }
    pthread_mutex_unlock(&p->mu);
    if (!k) { if (A3) wr64(A3, 0); set_last_error(258); RET(0); return; }   // WAIT_TIMEOUT
    if (A1) wr32(A1, k->bytes);
    if (A2) wr64(A2, k->key);
    if (A3) wr64(A3, k->ov);
    free(k); RET(1);
}

// ================================ advapi32 ================================
// CryptoAPI: a context that hashes (MD5, SHA-1, SHA-256 through CommonCrypto) and gives random bytes. Keys and
// encryption are not available.
typedef struct { uint32_t alg; union { CC_MD5_CTX md5; CC_SHA1_CTX sha1; CC_SHA256_CTX sha256; } u; } Hash;
void I_advapi32_dll_CryptAcquireContextA(CPU *c) { if (A0) wr64(A0, 0xC0DE); RET(1); }
void I_advapi32_dll_CryptAcquireContextW(CPU *c) { if (A0) wr64(A0, 0xC0DE); RET(1); }
void I_advapi32_dll_CryptReleaseContext(CPU *c) { RET(1); }
void I_advapi32_dll_CryptGenRandom(CPU *c) { if (A2 && A1) arc4random_buf(PTR(A2), (size_t)(uint32_t)A1); RET(1); }
// CryptCreateHash(prov, alg, key, flags, *hash)
void I_advapi32_dll_CryptCreateHash(CPU *c) {
    uint32_t alg = (uint32_t)A1; Hash *h = calloc(1, sizeof *h); h->alg = alg;
    if (alg == 0x8003) CC_MD5_Init(&h->u.md5);
    else if (alg == 0x8004) CC_SHA1_Init(&h->u.sha1);
    else if (alg == 0x800C) CC_SHA256_Init(&h->u.sha256);
    else { free(h); set_last_error(0x80090008u); RET(0); return; }   // NTE_BAD_ALGID
    wr64(AN(4), G(h)); RET(1);
}
void I_advapi32_dll_CryptHashData(CPU *c) {
    Hash *h = PTR(A0); const void *d = PTR(A1); CC_LONG n = (CC_LONG)A2;
    if (h->alg == 0x8003) CC_MD5_Update(&h->u.md5, d, n);
    else if (h->alg == 0x8004) CC_SHA1_Update(&h->u.sha1, d, n);
    else CC_SHA256_Update(&h->u.sha256, d, n);
    RET(1);
}
// CryptGetHashParam(hash, param, data, *len, flags): HP_HASHVAL (2), HP_HASHSIZE (4)
void I_advapi32_dll_CryptGetHashParam(CPU *c) {
    Hash *h = PTR(A0); uint32_t param = (uint32_t)A1, size = h->alg == 0x8003 ? 16 : h->alg == 0x8004 ? 20 : 32;
    if (param == 4) { if (A2) wr32(A2, size); wr32(A3, 4); RET(1); return; }
    if (param != 2) { set_last_error(0x80090009u); RET(0); return; }   // NTE_BAD_FLAGS
    if (!A2 || rd32(A3) < size) { wr32(A3, size); set_last_error(234); RET(!A2); return; }   // ERROR_MORE_DATA
    if (h->alg == 0x8003) CC_MD5_Final(PTR(A2), &h->u.md5);
    else if (h->alg == 0x8004) CC_SHA1_Final(PTR(A2), &h->u.sha1);
    else CC_SHA256_Final(PTR(A2), &h->u.sha256);
    wr32(A3, size); RET(1);
}
void I_advapi32_dll_CryptDestroyHash(CPU *c) { free(PTR(A0)); RET(1); }
void I_advapi32_dll_CryptImportKey(CPU *c) { set_last_error(0x80090009u); RET(0); }
void I_advapi32_dll_CryptEncrypt(CPU *c) { set_last_error(0x80090003u); RET(0); }   // NTE_BAD_KEY
void I_advapi32_dll_CryptDestroyKey(CPU *c) { RET(1); }
// the event log: accepted and dropped
void I_advapi32_dll_RegisterEventSourceW(CPU *c) { RET(0xE7E7); }
void I_advapi32_dll_ReportEventW(CPU *c) { RET(1); }
void I_advapi32_dll_DeregisterEventSource(CPU *c) { RET(1); }
// process tokens: not available (callers take the non-elevated path)
void I_advapi32_dll_OpenProcessToken(CPU *c) { set_last_error(5); RET(0); }
void I_advapi32_dll_GetTokenInformation(CPU *c) { set_last_error(6); RET(0); }
void I_advapi32_dll_GetSidSubAuthority(CPU *c) { static uint32_t zero; RET(G(&zero)); }
void I_advapi32_dll_GetUserNameW(CPU *c) {
    uint32_t len = put_w(A0, rd32(A1), "Player");
    if (!len) { wr32(A1, 7); set_last_error(122); RET(0); return; }
    wr32(A1, len + 1); RET(1);
}
// the registry is empty and cannot be written (as the A versions in system.c)
void I_advapi32_dll_RegCreateKeyExW(CPU *c) { if (AN(7)) wr64(AN(7), 0); RET(2); }
void I_advapi32_dll_RegCreateKeyW(CPU *c) { if (A2) wr64(A2, 0); RET(2); }
void I_advapi32_dll_RegSetValueExW(CPU *c) { RET(6); }

// ================================ crypt32: no certificate store ================================
void I_crypt32_dll_CertOpenStore(CPU *c) { set_last_error(2); RET(0); }
void I_crypt32_dll_CertCloseStore(CPU *c) { RET(1); }
void I_crypt32_dll_CertAddEncodedCertificateToStore(CPU *c) { set_last_error(6); RET(0); }
void I_crypt32_dll_CertFreeCertificateContext(CPU *c) { RET(1); }
void I_crypt32_dll_CertGetCertificateChain(CPU *c) { set_last_error(6); RET(0); }
void I_crypt32_dll_CertFreeCertificateChain(CPU *c) { }
void I_crypt32_dll_CertVerifyCertificateChainPolicy(CPU *c) { RET(0); }

// ================================ hid / setupapi: no raw HID devices (pads come through GameController) ========
void I_hid_dll_HidD_GetHidGuid(CPU *c) {   // {4D1E55B2-F16F-11CF-88CB-001111000030}
    static const uint8_t g[16] = { 0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 };
    memcpy(PTR(A0), g, 16);
}
#define HIDP_INVALID 0xC0110001u
void I_hid_dll_HidD_GetAttributes(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetPreparsedData(CPU *c) { RET(0); }
void I_hid_dll_HidD_FreePreparsedData(CPU *c) { RET(1); }
void I_hid_dll_HidD_GetManufacturerString(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetProductString(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetSerialNumberString(CPU *c) { RET(0); }
void I_hid_dll_HidP_GetCaps(CPU *c) { RET(HIDP_INVALID); }
void I_hid_dll_HidP_GetButtonCaps(CPU *c) { RET(HIDP_INVALID); }
void I_hid_dll_HidP_GetValueCaps(CPU *c) { RET(HIDP_INVALID); }
void I_hid_dll_HidP_GetData(CPU *c) { RET(HIDP_INVALID); }
void I_hid_dll_HidP_MaxDataListLength(CPU *c) { RET(0); }
void I_hid_dll_HidP_SetUsageValue(CPU *c) { RET(HIDP_INVALID); }
void I_hid_dll_HidP_SetUsages(CPU *c) { RET(HIDP_INVALID); }
void I_setupapi_dll_SetupDiGetClassDevsA(CPU *c) { RET(0x5E7D); }   // an empty device set
void I_setupapi_dll_SetupDiEnumDeviceInfo(CPU *c) { set_last_error(259); RET(0); }   // ERROR_NO_MORE_ITEMS
void I_setupapi_dll_SetupDiEnumDeviceInterfaces(CPU *c) { set_last_error(259); RET(0); }
void I_setupapi_dll_SetupDiGetDeviceInterfaceDetailW(CPU *c) { set_last_error(259); RET(0); }
void I_setupapi_dll_SetupDiDestroyDeviceInfoList(CPU *c) { RET(1); }

// ================================ imm32: no input method ================================
void I_imm32_dll_ImmGetContext(CPU *c) { RET(0); }
void I_imm32_dll_ImmReleaseContext(CPU *c) { RET(1); }
void I_imm32_dll_ImmAssociateContext(CPU *c) { RET(0); }
void I_imm32_dll_ImmAssociateContextEx(CPU *c) { RET(1); }
void I_imm32_dll_ImmGetCompositionStringW(CPU *c) { RET(0); }
void I_imm32_dll_ImmSetCompositionStringW(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetConversionStatus(CPU *c) { RET(0); }
void I_imm32_dll_ImmSetOpenStatus(CPU *c) { RET(0); }

// ================================ winmm: no recording devices; output goes through WASAPI ================
void I_winmm_dll_waveInGetNumDevs(CPU *c) { RET(0); }
void I_winmm_dll_waveInGetDevCapsA(CPU *c) { RET(2); }   // MMSYSERR_BADDEVICEID
void I_winmm_dll_waveInGetDevCapsW(CPU *c) { RET(2); }
void I_winmm_dll_waveInOpen(CPU *c) { RET(2); }
void I_winmm_dll_waveInClose(CPU *c) { RET(5); }          // MMSYSERR_INVALHANDLE
void I_winmm_dll_waveInPrepareHeader(CPU *c) { RET(5); }
void I_winmm_dll_waveInUnprepareHeader(CPU *c) { RET(5); }
void I_winmm_dll_waveInAddBuffer(CPU *c) { RET(5); }
void I_winmm_dll_waveInStart(CPU *c) { RET(5); }
void I_winmm_dll_waveInReset(CPU *c) { RET(5); }
void I_winmm_dll_waveOutGetDevCapsA(CPU *c) { RET(2); }
void I_winmm_dll_waveOutGetDevCapsW(CPU *c) { RET(2); }
void I_winmm_dll_waveOutGetPosition(CPU *c) { RET(5); }

// ================================ ole32 / oleaut32 ================================
void I_ole32_dll_CoCreateFreeThreadedMarshaler(CPU *c) { if (A1) wr64(A1, 0); RET(0x80004001u); }   // E_NOTIMPL
void I_ole32_dll_CoGetContextToken(CPU *c) { if (A0) wr64(A0, 0); RET(0x800401F0u); }   // CO_E_NOTINITIALIZED
void I_ole32_dll_CoSetProxyBlanket(CPU *c) { RET(0); }
void I_ole32_dll_PropVariantClear(CPU *c) { if (A0) memset(PTR(A0), 0, 24); RET(0); }
void I_ole32_dll_PropVariantCopy(CPU *c) { memcpy(PTR(A0), PTR(A1), 24); RET(0); }
// StringFromGUID2(guid, buf, n): "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}", 39 characters with the NUL
void I_ole32_dll_StringFromGUID2(CPU *c) {
    const uint8_t *g = PTR(A0); char s[40];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(A0), rd16(A0 + 4), rd16(A0 + 6),
             g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    RET(put_w(A1, (uint32_t)A2, s) ? 39 : 0);
}
// BSTR: a 4-byte byte count, then the characters and a NUL; the pointer is to the characters
static uint64_t bstr_alloc(const uint16_t *s, uint32_t nchars) {
    uint8_t *p = malloc(4 + 2 * (size_t)nchars + 2); if (!p) return 0;
    memcpy(p, &(uint32_t){ 2 * nchars }, 4);
    if (s) memcpy(p + 4, s, 2 * (size_t)nchars); else memset(p + 4, 0, 2 * (size_t)nchars);
    memset(p + 4 + 2 * (size_t)nchars, 0, 2);
    return G(p + 4);
}
void I_oleaut32_dll__2(CPU *c) { RET(A0 ? bstr_alloc(PTR(A0), (uint32_t)w16len(PTR(A0))) : 0); }   // SysAllocString
void I_oleaut32_dll__4(CPU *c) { RET(bstr_alloc(A0 ? PTR(A0) : NULL, (uint32_t)A1)); }          // SysAllocStringLen
void I_oleaut32_dll__6(CPU *c) { if (A0) free(PTR(A0 - 4)); }                                   // SysFreeString
void I_oleaut32_dll__7(CPU *c) { RET(A0 ? rd32(A0 - 4) / 2 : 0); }                              // SysStringLen
void I_oleaut32_dll__8(CPU *c) { if (A0) memset(PTR(A0), 0, 24); }                              // VariantInit
void I_oleaut32_dll__9(CPU *c) {                                                                // VariantClear
    if (A0) { if (rd16(A0) == 8 && rd64(A0 + 8)) free(PTR(rd64(A0 + 8) - 4)); memset(PTR(A0), 0, 24); }   // VT_BSTR
    RET(0);
}
void I_oleaut32_dll__12(CPU *c) { RET(0x80020005u); }   // VariantChangeType: DISP_E_TYPEMISMATCH

// ================================ shell32 / shlwapi ================================
// CommandLineToArgvW(cmd, *argc): Windows' rules (quotes; 2n backslashes + quote -> n and a quote toggle;
// 2n+1 -> n and a literal quote). One LocalAlloc'd block: the pointers, then the strings.
void I_shell32_dll_CommandLineToArgvW(CPU *c) {
    const uint16_t *s = PTR(A0); size_t len = w16len(s);
    uint16_t *buf = calloc(len + 2, 2); uint16_t **args = calloc(len / 2 + 2, sizeof *args);
    int argc = 0; size_t o = 0; const uint16_t *p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        args[argc++] = buf + o; int q = 0;
        while (*p && (q || (*p != ' ' && *p != '\t'))) {
            if (*p == '\\') {
                size_t n = 0; while (*p == '\\') { n++; p++; }
                if (*p == '"') { for (size_t k = 0; k < n / 2; k++) buf[o++] = '\\'; if (n & 1) { buf[o++] = '"'; p++; } }
                else for (size_t k = 0; k < n; k++) buf[o++] = '\\';
            } else if (*p == '"') { q = !q; p++; }
            else buf[o++] = *p++;
        }
        buf[o++] = 0;
    }
    size_t strbytes = 2 * o, hdr = 8 * ((size_t)argc + 1);
    uint8_t *blk = rt_heap_alloc(hdr + strbytes + 2, 1);
    memcpy(blk + hdr, buf, strbytes);
    for (int i = 0; i < argc; i++) wr64(G(blk) + 8 * (uint64_t)i, G(blk + hdr + 2 * (size_t)(args[i] - buf)));
    free(buf); free(args);
    if (A1) wr32(A1, (uint32_t)argc);
    RET(G(blk));
}
static int remove_tree(const char *h) {
    char cmd[2048]; snprintf(cmd, sizeof cmd, "/bin/rm -rf '%s'", h);
    return strchr(h, '\'') ? -1 : system(cmd);
}
// SHFileOperationW(SHFILEOPSTRUCTW*): FO_DELETE (3) of each path in the double-NUL list; other operations fail
void I_shell32_dll_SHFileOperationW(CPU *c) {
    uint64_t op = A0; uint32_t f = rd32(op + 8); uint64_t from = rd64(op + 16);
    if (f != 3) { RET(0x7C); return; }   // DE_INVALIDFILES
    for (const uint16_t *p = PTR(from); *p; p += w16len(p) + 1) {
        char *w = w16_to_utf8(p), *h = rt_host_path(w);
        if (h) remove_tree(h);
        free(w); free(h);
    }
    RET(0);
}
// DllGetVersion(DLLVERSIONINFO*: cbSize, major, minor, build, platform): shell32 6.0 of Windows 10 (Unity refuses to
// start on a shell32 without it: "Unsupported platform")
void I_shell32_dll_DllGetVersion(CPU *c) {
    uint64_t p = A0;
    wr32(p + 4, 6); wr32(p + 8, 0); wr32(p + 12, 19041); wr32(p + 16, 2);   // DLLVER_PLATFORM_NT
    RET(0);
}
void I_shlwapi_dll_PathFileExistsW(CPU *c) {
    char *w = w_str(A0), *h = w ? rt_host_path(w) : NULL; int ok = h && access(h, F_OK) == 0;
    free(w); free(h); RET(ok);
}
// PathCanonicalizeW(dst, src): "." and ".." components resolved
void I_shlwapi_dll_PathCanonicalizeW(CPU *c) {
    char *s = w_str(A1); if (!s) { RET(0); return; }
    char out[1024] = ""; size_t n = 0; char *save = NULL;
    int lead = s[0] == '\\';
    for (char *tok = strtok_r(s, "\\", &save); tok; tok = strtok_r(NULL, "\\", &save)) {
        if (!strcmp(tok, ".")) continue;
        if (!strcmp(tok, "..")) { char *b = strrchr(out, '\\'); if (b) { *b = 0; n = (size_t)(b - out); } else { out[0] = 0; n = 0; } continue; }
        n += (size_t)snprintf(out + n, sizeof out - n, "%s%s", n || lead ? "\\" : "", tok);
    }
    if (!n) snprintf(out, sizeof out, "\\");
    put_w(A0, 260, out); free(s); RET(1);
}
void I_shlwapi_dll_SHDeleteKeyW(CPU *c) { RET(2); }

// ================================ user32 ================================
void I_user32_dll_AllowSetForegroundWindow(CPU *c) { RET(1); }
void I_user32_dll_CopyImage(CPU *c) { RET(A0); }
void I_user32_dll_DragDetect(CPU *c) { RET(0); }
void I_user32_dll_EnumWindows(CPU *c) { RET(1); }
void I_user32_dll_GetCaretBlinkTime(CPU *c) { RET(530); }
void I_user32_dll_GetKeyboardLayoutNameW(CPU *c) { put_w(A0, 9, "00000409"); RET(1); }
void I_user32_dll_GetMessageExtraInfo(CPU *c) { RET(0); }
void I_user32_dll_GetProcessWindowStation(CPU *c) { RET(0x3A10); }
void I_user32_dll_GetThreadDesktop(CPU *c) { RET(0x3A20); }
// GetUserObjectInformation(obj, index, buf, len, *needed): UOI_FLAGS (1) of the window station: visible
// (WSF_VISIBLE), which is what the CRT checks before it shows a message box
static void user_object_info(CPU *c) {
    if ((uint32_t)A1 != 1) { set_last_error(87); RET(0); return; }
    if (AN(4)) wr32(AN(4), 12);
    if (A3 < 12) { set_last_error(122); RET(0); return; }
    wr32(A2, 0); wr32(A2 + 4, 0); wr32(A2 + 8, 1); RET(1);
}
void I_user32_dll_GetUserObjectInformationA(CPU *c) { user_object_info(c); }
void I_user32_dll_GetUserObjectInformationW(CPU *c) { user_object_info(c); }
// dialogs: none are created
void I_user32_dll_CreateDialogParamA(CPU *c) { set_last_error(1813); RET(0); }
void I_user32_dll_CreateDialogParamW(CPU *c) { set_last_error(1813); RET(0); }
void I_user32_dll_IsDialogMessageW(CPU *c) { RET(0); }
void I_user32_dll_CheckDlgButton(CPU *c) { RET(1); }
void I_user32_dll_IsDlgButtonChecked(CPU *c) { RET(0); }
void I_user32_dll_SendDlgItemMessageW(CPU *c) { RET(0); }
void I_user32_dll_SetDlgItemTextW(CPU *c) { RET(1); }
void I_user32_dll_SendMessageTimeoutA(CPU *c) { if (AN(6)) wr64(AN(6), 0); RET(1); }
// raw input: no raw devices (keyboard, mouse and pads arrive as messages and through GameController)
void I_user32_dll_RegisterRawInputDevices(CPU *c) { RET(1); }
void I_user32_dll_GetRawInputDeviceList(CPU *c) { if (A1) wr32(A1, 0); RET(0); }
void I_user32_dll_GetRawInputDeviceInfoW(CPU *c) { RET(0xFFFFFFFFu); }
void I_user32_dll_GetRawInputData(CPU *c) { RET(0xFFFFFFFFu); }
// MsgWaitForMultipleObjects(n, handles, all, ms, mask): the objects only (messages are pumped elsewhere)
void I_user32_dll_MsgWaitForMultipleObjects(CPU *c) {
    uint32_t n = (uint32_t)A0, ms = (uint32_t)A3;
    if (!n) { if (ms) { struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&ts, NULL); } RET(258); return; }
    RET(h_wait((int)n, PTR(A1), (int)A2, ms));
}
// SystemParametersInfoW: SystemParametersInfoA, except the font metrics (wide LOGFONTs), which are left zero
void I_user32_dll_SystemParametersInfoW(CPU *c) {
    if ((uint32_t)A0 == 0x29) { uint32_t cb = rd32(A2); if (cb >= 8 && cb <= 600) memset(PTR(A2 + 4), 0, cb - 4); RET(1); return; }
    I_user32_dll_SystemParametersInfoA(c);
}

// ================================ the rest ================================
void I_dwmapi_dll_DwmGetWindowAttribute(CPU *c) { RET(0x80004005u); }   // E_FAIL: no compositor attributes
void I_iphlpapi_dll_GetNetworkParams(CPU *c) { RET(50); }               // ERROR_NOT_SUPPORTED
void I_version_dll_GetFileVersionInfoSizeA(CPU *c) { if (A1) wr32(A1, 0); set_last_error(1813); RET(0); }
void I_version_dll_GetFileVersionInfoA(CPU *c) { set_last_error(1813); RET(0); }
void I_version_dll_VerQueryValueA(CPU *c) { RET(0); }
void I_windowscodecs_dll_WICConvertBitmapSource(CPU *c) { RET(0x80004001u); }
// WINHTTP_CURRENT_USER_IE_PROXY_CONFIG: no proxy, no auto-detection
void I_winhttp_dll_WinHttpGetIEProxyConfigForCurrentUser(CPU *c) { memset(PTR(A0), 0, 32); RET(1); }
// ws2_32: the overlapped forms and name lookups the engine's network layer imports, unavailable for now
#define WSAEOPNOTSUPP 10045
void I_ws2_32_dll_WSAIoctl(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_WSAPoll(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_WSARecv(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_WSARecvFrom(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_WSASend(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_WSASendDisconnect(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0xFFFFFFFFu); }
void I_ws2_32_dll_getnameinfo(CPU *c) { RET(11003); }   // WSANO_RECOVERY
void I_ws2_32_dll__51(CPU *c) { set_last_error(11001); RET(0); }   // gethostbyaddr
void I_ws2_32_dll__53(CPU *c) { set_last_error(11001); RET(0); }   // getprotobyname
void I_wsock32_dll__51(CPU *c) { set_last_error(11001); RET(0); }
void I_wsock32_dll__103(CPU *c) { set_last_error(WSAEOPNOTSUPP); RET(0); }   // WSAAsyncGetHostByName
void I_wsock32_dll__108(CPU *c) { RET(0); }                                  // WSACancelAsyncRequest

// ---------------- DXVK (d3d11.dll and dxgi.dll, built with MinGW) ----------------
// Kernel-mode display (D3DKMT*) and display configuration calls serve DXVK's shared resources, HDR and monitor
// names: unavailable, as on a Windows driver without them, and DXVK goes without.
#define STATUS_NOT_SUPPORTED 0xC00000BBu
#define D3DKMT(name) void I_gdi32_dll_D3DKMT##name(CPU *c) { RET(STATUS_NOT_SUPPORTED); }
D3DKMT(CloseAdapter) D3DKMT(CreateDCFromMemory) D3DKMT(CreateDevice) D3DKMT(CreateKeyedMutex2) D3DKMT(DestroyAllocation)
D3DKMT(DestroyDCFromMemory) D3DKMT(DestroyDevice) D3DKMT(DestroyKeyedMutex) D3DKMT(DestroySynchronizationObject)
D3DKMT(Escape) D3DKMT(OpenAdapterFromLuid) D3DKMT(OpenKeyedMutex) D3DKMT(OpenResource2) D3DKMT(OpenResourceFromNtHandle)
D3DKMT(OpenSyncObjectFromNtHandle) D3DKMT(OpenSynchronizationObject) D3DKMT(QueryResourceInfo)
D3DKMT(QueryResourceInfoFromNtHandle) D3DKMT(ShareObjects)
void I_user32_dll_GetDisplayConfigBufferSizes(CPU *c) { if (A1) wr32(A1, 0); if (A2) wr32(A2, 0); RET(50); }   // ERROR_NOT_SUPPORTED
void I_user32_dll_QueryDisplayConfig(CPU *c) { RET(50); }
void I_user32_dll_DisplayConfigGetDeviceInfo(CPU *c) { RET(50); }
// device enumeration (DXVK reads the GPU's driver key for its version): no device information set
void I_setupapi_dll_SetupDiGetClassDevsW(CPU *c) { set_last_error(13); RET((uint64_t)-1); }
void I_setupapi_dll_SetupDiOpenDevRegKey(CPU *c) { set_last_error(13); RET((uint64_t)-1); }
void I_kernel32_dll_DeviceIoControl(CPU *c) { set_last_error(50); RET(0); }
void I_kernel32_dll_ProcessIdToSessionId(CPU *c) { if (A1) wr32(A1, 1); RET(1); }
void I_kernel32_dll_SetProcessAffinityMask(CPU *c) { RET(1); }
void I_kernel32_dll_SetThreadContext(CPU *c) { set_last_error(50); RET(0); }
// RtlUnwindEx: MinGW's C++ exceptions unwind through it (libgcc's SEH personality); not supported yet
void I_kernel32_dll_RtlUnwindEx(CPU *c) { rt_log("[win32] RtlUnwindEx: a MinGW C++ exception (not supported)\n"); rt_backtrace(c); abort(); }
void I_advapi32_dll_AllocateLocallyUniqueId(CPU *c) {
    static _Atomic uint64_t next = 0x10000;
    uint64_t v = atomic_fetch_add(&next, 1); wr32(A0, (uint32_t)v); wr32(A0 + 4, (uint32_t)(v >> 32)); RET(1);
}
void I_advapi32_dll_RegNotifyChangeKeyValue(CPU *c) { RET(0); }   // never signalled: the keys do not change

// ntdll: RtlDllShutdownInProgress, which DXVK asks (through GetProcAddress) when a device is released: the process
// is not shutting down.
void I_ntdll_dll_RtlDllShutdownInProgress(CPU *c) { RET(0); }
