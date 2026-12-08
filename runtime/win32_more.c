// Win32 and C runtime functions first needed by Unreal Engine 5 (SILENT HILL 2): time, locale names, process and
// system queries, NUMA, one-time initialization, consoles, and the small CRT entries the engine's startup touches.
#include "rt.h"
#include "handles.h"
#include "game.h"
#include <ctype.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>

#define CRT(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)
#define INVALID_HANDLE 0xFFFFFFFFFFFFFFFFull

// a string result in a guest buffer of n units (wide: UTF-16): the length written, or the size needed with the
// terminator when it does not fit (the GetXxx convention), as files.c's put_str
static uint32_t put_text(uint64_t buf, uint32_t n, const char *s, int wide) {
    if (!wide) {
        uint32_t L = (uint32_t)strlen(s);
        if (!buf || n <= L) return L + 1;
        memcpy(PTR(buf), s, L + 1); return L;
    }
    uint16_t *w = utf8_to_w16(s); uint32_t L = (uint32_t)w16len(w);
    if (!buf || n <= L) { free(w); return L + 1; }
    memcpy(PTR(buf), w, (L + 1) * 2); free(w); return L;
}
static uint64_t unix_to_filetime(int64_t sec, int64_t nsec) { return (uint64_t)(sec + 11644473600ll) * 10000000ull + (uint64_t)nsec / 100; }

// ---------------- time ----------------
// GetLocalTime(SYSTEMTIME *): local { year, month, weekday, day, hour, minute, second, ms } as WORDs
void I_kernel32_dll_GetLocalTime(CPU *c) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm t; localtime_r(&ts.tv_sec, &t);
    uint16_t v[8] = { (uint16_t)(t.tm_year + 1900), (uint16_t)(t.tm_mon + 1), (uint16_t)t.tm_wday, (uint16_t)t.tm_mday,
                      (uint16_t)t.tm_hour, (uint16_t)t.tm_min, (uint16_t)t.tm_sec, (uint16_t)(ts.tv_nsec / 1000000) };
    memcpy(PTR(A0), v, 16);
}
// GetDynamicTimeZoneInformation(DYNAMIC_TIME_ZONE_INFORMATION *, 432 bytes): TIME_ZONE_INFORMATION (172 bytes), then
// TimeZoneKeyName[128] and DynamicDaylightTimeDisabled
void I_kernel32_dll_GetTimeZoneInformation(CPU *c);
void I_kernel32_dll_GetDynamicTimeZoneInformation(CPU *c) {
    uint64_t b = A0; memset(PTR(b), 0, 432);
    I_kernel32_dll_GetTimeZoneInformation(c);
    memcpy(PTR(b + 172), PTR(b + 4), 64);   // the key name: the zone's name
    wr8(b + 428, 1);
    RET(0);
}
// CompareFileTime(a, b): -1, 0, 1
void I_kernel32_dll_CompareFileTime(CPU *c) { uint64_t a = rd64(A0), b = rd64(A1); RET((uint32_t)(a < b ? -1 : a > b)); }
// GetProcessTimes(process, *creation, *exit, *kernel, *user)
void I_kernel32_dll_GetProcessTimes(CPU *c) {
    static uint64_t started;
    if (!started) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); started = unix_to_filetime(ts.tv_sec, ts.tv_nsec); }
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    if (A1) wr64(A1, started);
    if (A2) wr64(A2, 0);
    if (A3) wr64(A3, (uint64_t)ru.ru_stime.tv_sec * 10000000ull + (uint64_t)ru.ru_stime.tv_usec * 10);
    if (AN(4)) wr64(AN(4), (uint64_t)ru.ru_utime.tv_sec * 10000000ull + (uint64_t)ru.ru_utime.tv_usec * 10);
    RET(1);
}

// ---------------- locale names (the user's locale is reported as en-US, as GetUserDefaultLCID does) ----------------
void I_kernel32_dll_GetUserDefaultLocaleName(CPU *c) { uint32_t r = put_text(A0, (uint32_t)A1, "en-US", 1); RET(r < (uint32_t)A1 ? r + 1 : 0); }
// LCIDToLocaleName(lcid, name, n, flags) / LocaleNameToLCID(name, flags) / ResolveLocaleName(in, out, n)
void I_kernel32_dll_LCIDToLocaleName(CPU *c) { uint32_t r = put_text(A1, (uint32_t)A2, "en-US", 1); RET(r < (uint32_t)A2 || !A1 ? r + (A1 ? 1 : 0) : 0); }
void I_kernel32_dll_LocaleNameToLCID(CPU *c) { RET(0x409); }
void I_kernel32_dll_ResolveLocaleName(CPU *c) { uint32_t r = put_text(A1, (uint32_t)A2, "en-US", 1); RET(r < (uint32_t)A2 ? r + 1 : 0); }
// GetLocaleInfoW(lcid, type, buf, n): GetLocaleInfoEx's values
void I_kernel32_dll_GetLocaleInfoEx(CPU *c);
void I_kernel32_dll_GetLocaleInfoW(CPU *c) { c->rcx = 0; I_kernel32_dll_GetLocaleInfoEx(c); }
void I_kernel32_dll_GetUserGeoID(CPU *c) { RET(244); }   // United States
// GetGeoInfoW(geoid, type, buf, n, lang): GEO_ISO2 (4) and GEO_ISO3 (5); other types are not known
void I_kernel32_dll_GetGeoInfoW(CPU *c) {
    const char *s = (uint32_t)A1 == 4 ? "US" : (uint32_t)A1 == 5 ? "USA" : NULL;
    if (!s) { set_last_error(87); RET(0); return; }
    uint32_t r = put_text(A2, (uint32_t)A3, s, 1);
    RET(A2 && r >= (uint32_t)A3 ? 0 : r + 1);
}
// Get{Number,Currency,Date,Time}FormatEx: no formatting tables; the callers fall back to their own formatting
void I_kernel32_dll_GetNumberFormatEx(CPU *c) { set_last_error(87); RET(0); }
void I_kernel32_dll_GetCurrencyFormatEx(CPU *c) { set_last_error(87); RET(0); }
void I_kernel32_dll_GetDateFormatEx(CPU *c) { set_last_error(87); RET(0); }
void I_kernel32_dll_GetTimeFormatEx(CPU *c) { set_last_error(87); RET(0); }

// ---------------- system and process queries ----------------
void I_kernel32_dll_GetSystemInfo(CPU *c);
void I_kernel32_dll_GetNativeSystemInfo(CPU *c) { I_kernel32_dll_GetSystemInfo(c); }
void I_kernel32_dll_GetLargePageMinimum(CPU *c) { RET(0); }   // no large pages
// One NUMA node, one processor group
void I_kernel32_dll_GetNumaHighestNodeNumber(CPU *c) { if (A0) wr32(A0, 0); RET(1); }
void I_kernel32_dll_GetNumaNodeProcessorMask(CPU *c) { if ((uint8_t)A0) { set_last_error(87); RET(0); return; } wr64(A1, rt_cpu_mask()); RET(1); }
void I_kernel32_dll_GetNumaNodeProcessorMaskEx(CPU *c) {   // (node, GROUP_AFFINITY *): { KAFFINITY Mask; WORD Group; WORD Reserved[3]; }
    if ((uint16_t)A0) { set_last_error(87); RET(0); return; }
    memset(PTR(A1), 0, 16); wr64(A1, rt_cpu_mask()); RET(1);
}
void I_kernel32_dll_GetNumaProcessorNode(CPU *c) { wr8(A1, 0); RET(1); }
void I_kernel32_dll_GetNumaProcessorNodeEx(CPU *c) { wr16(A1, 0); RET(1); }
void I_kernel32_dll_GetThreadIdealProcessorEx(CPU *c) { if (A1) memset(PTR(A1), 0, 4); RET(1); }   // PROCESSOR_NUMBER { Group, Number, Reserved }
// GetSystemPowerStatus(SYSTEM_POWER_STATUS *, 12 bytes): on AC power, no battery information
void I_kernel32_dll_GetSystemPowerStatus(CPU *c) {
    uint64_t b = A0;
    wr8(b, 1); wr8(b + 1, 128); wr8(b + 2, 255); wr8(b + 3, 0); wr32(b + 4, 0xFFFFFFFFu); wr32(b + 8, 0xFFFFFFFFu);
    RET(1);
}
// K32GetProcessMemoryInfo(process, PROCESS_MEMORY_COUNTERS[_EX] *, cb): the process's physical footprint
void I_kernel32_dll_K32GetProcessMemoryInfo(CPU *c) {
    uint64_t b = A1; uint32_t cb = (uint32_t)A2;
    if (cb < 72) { set_last_error(24); RET(0); return; }   // ERROR_BAD_LENGTH
    task_vm_info_data_t vm; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    uint64_t now = 0, peak = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &n) == KERN_SUCCESS) { now = vm.phys_footprint; peak = (uint64_t)vm.ledger_phys_footprint_peak; }
    if (peak < now) peak = now;
    memset(PTR(b), 0, cb >= 80 ? 80 : 72);
    wr32(b, cb >= 80 ? 80 : 72);
    wr64(b + 8, peak); wr64(b + 16, now);     // PeakWorkingSetSize, WorkingSetSize
    wr64(b + 56, now); wr64(b + 64, peak);    // PagefileUsage, PeakPagefileUsage
    if (cb >= 80) wr64(b + 72, now);          // PrivateUsage
    RET(1);
}
void I_kernel32_dll_GetProcessHandleCount(CPU *c) { if (A1) wr32(A1, 64); RET(1); }
// GetExitCodeProcess(process, *code): this process is the only one there is
void I_kernel32_dll_GetExitCodeProcess(CPU *c) { if (A1) wr32(A1, 259); RET(1); }   // STILL_ACTIVE
void I_kernel32_dll_SetThreadErrorMode(CPU *c) { if (A1) wr32(A1, 0); RET(1); }
void I_kernel32_dll_SetHandleInformation(CPU *c) { RET(1); }
void I_kernel32_dll_VirtualUnlock(CPU *c) { RET(1); }
void I_kernel32_dll_SetCriticalSectionSpinCount(CPU *c) { RET(0); }   // the previous spin count
void I_kernel32_dll_DebugBreak(CPU *c) { rt_log("[win32] DebugBreak (return 0x%llx)\n", (unsigned long long)rd64(c->rsp)); rt_backtrace(c); }
void I_kernel32_dll_RtlCaptureStackBackTrace(CPU *c) { if (AN(4)) wr32(AN(4), 0); RET(0); }   // no frames captured
// SetDllDirectoryW / GetDllDirectoryW: translated DLLs are found by the runtime, not by a search path
void I_kernel32_dll_SetDllDirectoryW(CPU *c) { RET(1); }
void I_kernel32_dll_GetDllDirectoryW(CPU *c) { if (A1 && A0) wr16(A1, 0); RET(0); }
// resources: the image's resource section is not served
void I_kernel32_dll_FindResourceW(CPU *c) { set_last_error(1813); RET(0); }   // ERROR_RESOURCE_TYPE_NOT_FOUND
void I_kernel32_dll_LoadResource(CPU *c) { RET(0); }
void I_kernel32_dll_LockResource(CPU *c) { RET(0); }
void I_kernel32_dll_SizeofResource(CPU *c) { RET(0); }
// process and thread snapshots: none (callers treat INVALID_HANDLE_VALUE as "no list")
void I_kernel32_dll_CreateToolhelp32Snapshot(CPU *c) { set_last_error(5); RET(INVALID_HANDLE); }
void I_kernel32_dll_Process32FirstW(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Process32NextW(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Thread32First(CPU *c) { set_last_error(18); RET(0); }
void I_kernel32_dll_Thread32Next(CPU *c) { set_last_error(18); RET(0); }
// K32EnumProcessModules[Ex](process, modules, cb, *needed): the exe
void I_kernel32_dll_K32EnumProcessModules(CPU *c) { if ((uint32_t)A2 >= 8) wr64(A1, gimage_base); if (A3) wr32(A3, 8); RET(1); }
void I_kernel32_dll_K32EnumProcessModulesEx(CPU *c) { I_kernel32_dll_K32EnumProcessModules(c); }
// K32GetModuleFileNameExW(process, module, name, n) / QueryFullProcessImageNameW(process, flags, name, *n)
void I_kernel32_dll_GetModuleFileNameW(CPU *c);
void I_kernel32_dll_K32GetModuleFileNameExW(CPU *c) { c->rcx = A1; c->rdx = A2; c->r8 = A3; I_kernel32_dll_GetModuleFileNameW(c); }
void I_kernel32_dll_QueryFullProcessImageNameW(CPU *c) {
    uint64_t pn = A3; uint32_t n = rd32(pn);
    c->rcx = 0; c->rdx = A2; c->r8 = n; I_kernel32_dll_GetModuleFileNameW(c);
    uint32_t r = (uint32_t)c->rax;
    if (!r || r >= n) { set_last_error(122); RET(0); return; }
    wr32(pn, r); RET(1);
}
// GetModuleHandleExA(flags, name or address, *module)
void I_kernel32_dll_GetModuleHandleExW(CPU *c);
void I_kernel32_dll_GetModuleHandleExA(CPU *c) {
    if ((A0 & 4) || !A1) { I_kernel32_dll_GetModuleHandleExW(c); return; }
    uint16_t *w = utf8_to_w16(PTR(A1)); c->rdx = G(w); I_kernel32_dll_GetModuleHandleExW(c); free(w);
}

// ---------------- one-time initialization (the two-call form) ----------------
// INIT_ONCE as InitOnceExecuteOnce keeps it (handles.c): 0 not run, 1 running, 2 done. A context given to
// InitOnceComplete is kept in the upper bits (contexts are pointers aligned to 4, as Windows requires).
static pthread_mutex_t once_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t once_cv = PTHREAD_COND_INITIALIZER;
// InitOnceBeginInitialize(once, flags, *pending, *context)
void I_kernel32_dll_InitOnceBeginInitialize(CPU *c) {
    uint64_t *w = PTR(A0); uint32_t flags = (uint32_t)A1; uint64_t pending = A2, ctx = A3;
    for (;;) {
        uint64_t v = __atomic_load_n(w, __ATOMIC_ACQUIRE);
        if ((v & 3) == 2) { wr32(pending, 0); if (ctx) wr64(ctx, v & ~3ull); RET(1); return; }
        if (flags & 1) { set_last_error(1); RET(0); return; }   // INIT_ONCE_CHECK_ONLY: not initialized yet
        if (v == 0) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(w, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { wr32(pending, 1); RET(1); return; }
            continue;
        }
        pthread_mutex_lock(&once_mu);
        while (__atomic_load_n(w, __ATOMIC_ACQUIRE) == 1) {
            struct timespec ts = { 0, 2000000 };   // (InitOnceExecuteOnce signals its own condition: poll)
            pthread_cond_timedwait_relative_np(&once_cv, &once_mu, &ts);
        }
        pthread_mutex_unlock(&once_mu);
    }
}
// InitOnceComplete(once, flags, context): INIT_ONCE_INIT_FAILED (4) puts it back to "not run"
void I_kernel32_dll_InitOnceComplete(CPU *c) {
    uint64_t *w = PTR(A0);
    pthread_mutex_lock(&once_mu);
    __atomic_store_n(w, ((uint32_t)A1 & 4) ? 0 : ((A2 & ~3ull) | 2), __ATOMIC_RELEASE);
    pthread_cond_broadcast(&once_cv);
    pthread_mutex_unlock(&once_mu);
    RET(1);
}

// ---------------- consoles: there is none ----------------
void I_kernel32_dll_GetConsoleWindow(CPU *c) { RET(0); }
void I_kernel32_dll_AttachConsole(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_FreeConsole(CPU *c) { RET(1); }
void I_kernel32_dll_SetConsoleCtrlHandler(CPU *c) { RET(1); }
void I_kernel32_dll_SetConsoleMode(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_SetConsoleTextAttribute(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_SetConsoleTitleA(CPU *c) { RET(1); }
void I_kernel32_dll_SetConsoleTitleW(CPU *c) { RET(1); }
void I_kernel32_dll_SetConsoleWindowInfo(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_ReadConsoleA(CPU *c) { set_last_error(6); RET(0); }
void I_kernel32_dll_WriteConsoleA(CPU *c) { if (A1 && (uint32_t)A2) fwrite(PTR(A1), 1, (uint32_t)A2, stderr); if (A3) wr32(A3, (uint32_t)A2); RET(1); }

// ---------------- files ----------------
// GetDiskFreeSpaceExW(dir, *availToCaller, *total, *totalFree)
void I_kernel32_dll_GetDiskFreeSpaceExA(CPU *c);
void I_kernel32_dll_GetDiskFreeSpaceExW(CPU *c) {
    char *d = A0 ? w16_to_utf8(PTR(A0)) : NULL;
    c->rcx = G(d); I_kernel32_dll_GetDiskFreeSpaceExA(c); free(d);
}
// GetLongPathNameW(short, long, n): there are no short names, so the path is its own long form (it has to exist)
void I_kernel32_dll_GetLongPathNameW(CPU *c) {
    char *s = w16_to_utf8(PTR(A0)); char *h = rt_host_path(s); struct stat st;
    if (!h || stat(h, &st)) { free(h); free(s); set_last_error(2); RET(0); return; }
    uint32_t r = put_text(A1, (uint32_t)A2, s, 1);
    free(h); free(s); RET(r);
}
// SetFileTime(file, *creation, *access, *write): the write time is the one a host file keeps
void I_kernel32_dll_SetFileTime(CPU *c) {
    HObj *o = h_get(A0);
    if (!o || o->type != HT_FILE) { set_last_error(6); RET(0); return; }
    if (A3) {
        uint64_t ft = rd64(A3); int64_t us = (int64_t)(ft / 10) - 11644473600000000ll;
        struct timeval tv[2] = { { us / 1000000, (int)(us % 1000000) }, { us / 1000000, (int)(us % 1000000) } };
        futimes(o->fd, tv);
    }
    RET(1);
}
// FormatMessageW(flags, source, id, lang, buffer, size, args): FormatMessageA's text in UTF-16
void I_kernel32_dll_FormatMessageW(CPU *c) {
    uint32_t flags = (uint32_t)A0, id = (uint32_t)A2, size = (uint32_t)AN(5); uint64_t buf = AN(4);
    char text[96];
    if (flags & 0xC00) { set_last_error(317); RET(0); return; }   // FROM_HMODULE / FROM_STRING: not served
    snprintf(text, sizeof text, id == 0 ? "The operation completed successfully.\r\n" : "Error %u.\r\n", id);
    uint16_t *w = utf8_to_w16(text); size_t n = w16len(w);
    if (flags & 0x100) {   // FORMAT_MESSAGE_ALLOCATE_BUFFER: a LocalAlloc'd buffer through buffer
        extern void *rt_heap_alloc(size_t n, int zero);
        uint16_t *p = rt_heap_alloc((n + 1 > size ? n + 1 : size) * 2, 0);
        if (!p) { free(w); set_last_error(8); RET(0); return; }
        memcpy(p, w, (n + 1) * 2); wr64(buf, G(p));
    } else {
        if (!buf || size <= n) { free(w); set_last_error(122); RET(0); return; }
        memcpy(PTR(buf), w, (n + 1) * 2);
    }
    free(w); RET(n);
}

// ---------------- C runtime ----------------
CRT(conio, _cputs) { if (A0) fputs(PTR(A0), stderr); RET(0); }
CRT(heap, _get_heap_handle) { extern uint64_t g_process_heap; RET(g_process_heap); }
CRT(heap, _heapchk) { RET(-2); }   // _HEAPOK
CRT(string, iswxdigit) { RET(iswxdigit((wint_t)(uint16_t)A0) != 0); }
// signal(sig, handler): the handlers are remembered, never called (faults are the runtime's to report); SIG_DFL back
CRT(runtime, signal) { RET(0); }
CRT(runtime, raise) { rt_log("[crt] raise(%d) (return 0x%llx)\n", (int)A0, (unsigned long long)rd64(c->rsp)); rt_backtrace(c); if ((int)A0 == 22) abort(); RET(0); }
// strerror_s(buf, n, errnum)
CRT(runtime, strerror_s) {
    if (!A0 || !A1) { RET(22); return; }
    snprintf(PTR(A0), (size_t)A1, "%s", strerror((int)A2)); RET(0);
}
// _beginthreadex(security, stack, start, arg, flags, *tid): CreateThread with a 32-bit thread function result
void I_kernel32_dll_CreateThread(CPU *c);
CRT(runtime, _beginthreadex) { I_kernel32_dll_CreateThread(c); }
void I_kernel32_dll_ExitThread(CPU *c);
CRT(runtime, _endthreadex) { I_kernel32_dll_ExitThread(c); }

// ---------------- dbghelp (the rest is in system.c): the image's headers; no symbols ----------------
// ImageNtHeader(base): the PE header of a mapped image (the loader keeps the first page of each image)
void I_dbghelp_dll_ImageNtHeader(CPU *c) {
    uint64_t b = A0;
    if (!b || rd16(b) != 0x5A4D) { set_last_error(193); RET(0); return; }   // ERROR_BAD_EXE_FORMAT
    RET(b + rd32(b + 0x3c));
}
void I_dbghelp_dll_SymInitializeW(CPU *c) { RET(1); }
void I_dbghelp_dll_SymSetSearchPathW(CPU *c) { RET(1); }
void I_dbghelp_dll_SymLoadModuleExW(CPU *c) { set_last_error(0); RET(0); }
void I_dbghelp_dll_SymUnloadModule64(CPU *c) { RET(1); }
void I_dbghelp_dll_SymGetModuleInfoW64(CPU *c) { set_last_error(126); RET(0); }

// ---------------- advapi32: security descriptors are accepted and ignored ----------------
void I_advapi32_dll_InitializeSecurityDescriptor(CPU *c) { if (A0) memset(PTR(A0), 0, 40); RET(1); }
void I_advapi32_dll_SetSecurityDescriptorDacl(CPU *c) { RET(1); }

// ---------------- C runtime: wide-string conversions ----------------
// The number at the start of a UTF-16 string, parsed by the host's strto* on a narrow copy (digits, signs and
// exponents are ASCII; anything else ends the number). *endp gets the wide position where parsing stopped.
static size_t narrow_num(uint64_t w, char *out, size_t n) {
    size_t k = 0;
    for (; k < n - 1; k++) { uint16_t ch = rd16(w + 2 * k); if (!ch) break; out[k] = ch < 128 ? (char)ch : '\x01'; }
    out[k] = 0; return k;
}
CRT(convert, wcstod) {
    char b[512], *e; narrow_num(A0, b, sizeof b);
    double v = strtod(b, &e);
    if (A1) wr64(A1, A0 + 2 * (uint64_t)(e - b));
    RETD(v);
}
CRT(convert, wcstoul) {
    char b[512], *e; narrow_num(A0, b, sizeof b);
    errno = 0; unsigned long long v = strtoull(b, &e, (int)A2);
    if (A1) wr64(A1, A0 + 2 * (uint64_t)(e - b));
    const char *p = b; while (isspace((unsigned char)*p)) p++;
    if (errno == ERANGE || (*p != '-' && v > 0xFFFFFFFFull)) v = 0xFFFFFFFFull;   // unsigned long is 32 bits on Windows
    RET((uint32_t)v);
}
CRT(convert, _wcstoi64) {
    char b[512], *e; narrow_num(A0, b, sizeof b);
    long long v = strtoll(b, &e, (int)A2);
    if (A1) wr64(A1, A0 + 2 * (uint64_t)(e - b));
    RET((uint64_t)v);
}
CRT(convert, _wcstoui64) {
    char b[512], *e; narrow_num(A0, b, sizeof b);
    unsigned long long v = strtoull(b, &e, (int)A2);
    if (A1) wr64(A1, A0 + 2 * (uint64_t)(e - b));
    RET(v);
}
CRT(convert, _wtoi64) { char b[512]; narrow_num(A0, b, sizeof b); RET((uint64_t)strtoll(b, NULL, 10)); }

// ---------------- C runtime: time zone, math, misc ----------------
// __tzname(): char *[2] (standard and daylight names); __timezone(): long * (seconds west of UTC); _tzset()
static char tz_std[32] = "UTC", tz_dst[32] = "UTC";
static uint64_t tz_names[2];
static int32_t tz_seconds;
static void tz_load(void) {
    time_t now = time(NULL); struct tm tm; localtime_r(&now, &tm);
    tzset();
    if (tzname[0]) snprintf(tz_std, sizeof tz_std, "%s", tzname[0]);
    if (tzname[1]) snprintf(tz_dst, sizeof tz_dst, "%s", tzname[1]);
    tz_names[0] = G(tz_std); tz_names[1] = G(tz_dst);
    tz_seconds = (int32_t)(-tm.tm_gmtoff + (tm.tm_isdst > 0 ? 3600 : 0));
}
CRT(time, _tzset) { tz_load(); }
CRT(time, __tzname) { if (!tz_names[0]) tz_load(); RET(G(tz_names)); }
CRT(time, __timezone) { if (!tz_names[0]) tz_load(); RET(G(&tz_seconds)); }
#include <math.h>
CRT(math, copysignf) { RETF(copysignf(AF(0), AF(1))); }
CRT(math, logbf) { RETF(logbf(AF(0))); }
CRT(math, modff) { float ip; float r = modff(AF(0), &ip); wr32(A1, *(uint32_t *)&ip); RETF(r); }
CRT(math, nextafterf) { RETF(nextafterf(AF(0), AF(1))); }
// div(numer, denom): div_t { quot, rem } fits a register, returned in rax
CRT(utility, div) { int32_t n = (int32_t)A0, d = (int32_t)A1; RET(d ? ((uint64_t)(uint32_t)(n % d) << 32) | (uint32_t)(n / d) : 0); }
// _mbspbrk(str, set): single-byte code page
CRT(multibyte, _mbspbrk) { char *p = strpbrk(PTR(A0), PTR(A1)); RET(G(p)); }

// ---------------- advapi32: tokens and privileges (none to adjust), registry writes, the event log ----------------
void I_advapi32_dll_OpenProcessToken(CPU *c) { set_last_error(5); RET(0); }
void I_advapi32_dll_LookupPrivilegeValueW(CPU *c) { set_last_error(1313); RET(0); }   // ERROR_NO_SUCH_PRIVILEGE
void I_advapi32_dll_AdjustTokenPrivileges(CPU *c) { set_last_error(6); RET(0); }
void I_advapi32_dll_AllocateLocallyUniqueId(CPU *c) { static _Atomic uint64_t next = 0x1000; wr64(A0, next++); RET(1); }
void I_advapi32_dll_RegCreateKeyExW(CPU *c) { RET(5); }     // ERROR_ACCESS_DENIED: there is no registry to write
void I_advapi32_dll_RegSetValueExW(CPU *c) { RET(5); }
void I_advapi32_dll_RegisterEventSourceW(CPU *c) { RET(0); }
void I_advapi32_dll_DeregisterEventSource(CPU *c) { RET(1); }
void I_advapi32_dll_ReportEventW(CPU *c) { RET(0); }

// ---------------- version.dll: files carry no version resources here ----------------
void I_version_dll_GetFileVersionInfoSizeW(CPU *c) { if (A1) wr32(A1, 0); set_last_error(1813); RET(0); }
void I_version_dll_GetFileVersionInfoW(CPU *c) { set_last_error(1813); RET(0); }
void I_version_dll_VerQueryValueW(CPU *c) { RET(0); }

// ---------------- graphics entry points of the Windows RHIs: no Direct3D here ----------------
// A game whose renderer is replaced never needs them; code that probes them (adapter lists for crash reports and
// hardware surveys, a fallback RHI's "is it supported") is told there is no device.
#define E_FAIL 0x80004005u
void I_dxgi_dll_CreateDXGIFactory(CPU *c) { if (A1) wr64(A1, 0); RET(E_FAIL); }
void I_dxgi_dll_CreateDXGIFactory1(CPU *c) { if (A1) wr64(A1, 0); RET(E_FAIL); }
void I_d3d11_dll_D3D11CreateDevice(CPU *c) { RET(E_FAIL); }
void I_d3d9_dll_D3DPERF_BeginEvent(CPU *c) { RET(0); }
void I_d3d9_dll_D3DPERF_EndEvent(CPU *c) { RET(0); }

// ---------------- dwmapi / uxtheme / UI Automation / IME: no compositor API, no themes, no assistive clients ----------------
void I_dwmapi_dll_DwmFlush(CPU *c) { RET(0); }
void I_dwmapi_dll_DwmIsCompositionEnabled(CPU *c) { if (A0) wr32(A0, 1); RET(0); }
void I_dwmapi_dll_DwmSetWindowAttribute(CPU *c) { RET(0); }
void I_dwmapi_dll_DwmGetCompositionTimingInfo(CPU *c) { RET(E_FAIL); }
void I_uxtheme_dll_SetWindowTheme(CPU *c) { RET(0); }
void I_uiautomationcore_dll_UiaClientsAreListening(CPU *c) { RET(0); }
void I_uiautomationcore_dll_UiaHostProviderFromHwnd(CPU *c) { if (A1) wr64(A1, 0); RET(E_FAIL); }
void I_uiautomationcore_dll_UiaRaiseAutomationEvent(CPU *c) { RET(0); }
void I_uiautomationcore_dll_UiaRaiseAutomationPropertyChangedEvent(CPU *c) { RET(0); }
void I_uiautomationcore_dll_UiaReturnRawElementProvider(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetContext(CPU *c) { RET(0); }
void I_imm32_dll_ImmReleaseContext(CPU *c) { RET(1); }
void I_imm32_dll_ImmCreateContext(CPU *c) { RET(0); }
void I_imm32_dll_ImmDestroyContext(CPU *c) { RET(1); }
void I_imm32_dll_ImmAssociateContext(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetCompositionStringW(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetDescriptionW(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetIMEFileNameW(CPU *c) { RET(0); }
void I_imm32_dll_ImmGetProperty(CPU *c) { RET(0); }
void I_imm32_dll_ImmNotifyIME(CPU *c) { RET(0); }
void I_imm32_dll_ImmSetCandidateWindow(CPU *c) { RET(0); }
void I_imm32_dll_ImmSetCompositionWindow(CPU *c) { RET(0); }

// ---------------- device enumeration (SetupAPI, the configuration manager, HID): no devices ----------------
// Games look here for controllers they talk to directly (DualSense features over HID). Controllers come through
// XInput (gamepad.m); an empty device list sends such code down its "not connected" path.
// The monitor class ({4d36e96e-e325-11ce-bfc1-08002be10318}) has one device, the monitor EnumDisplayDevicesW names
// (MONITOR\APP0000\...), with an EDID in its registry key that gives the screen's size. Unreal reads a monitor's native
// size this way (SetupDiGetClassDevsEx, SetupDiEnumDeviceInfo, CM_Get_Device_ID, SetupDiOpenDevRegKey, RegEnumValue
// "EDID") and leaves a monitor it finds no EDID for out of its list. Every other class has no devices.
#include <CoreGraphics/CoreGraphics.h>
#define MON_DEVSET 0x5345545550000001ull
#define MON_REGKEY 0x5345545550000002ull
#define MON_DEVINST 0x4D4F4E31u
static void mon_put_w(uint64_t at, const char *s, uint32_t max) { uint32_t i = 0; for (; s[i] && i + 1 < max; i++) wr16(at + 2 * i, (uint8_t)s[i]); wr16(at + 2 * i, 0); }
void I_setupapi_dll_SetupDiGetClassDevsExW(CPU *c) {
    static const uint8_t monitor[16] = { 0x6e, 0xe9, 0x36, 0x4d, 0x25, 0xe3, 0xce, 0x11, 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 };
    if (A0 && !memcmp(PTR(A0), monitor, 16)) { RET(MON_DEVSET); return; }
    set_last_error(13); RET(INVALID_HANDLE);                                                        // ERROR_INVALID_DATA
}
// SetupDiEnumDeviceInfo(set, index, SP_DEVINFO_DATA*): cbSize +0, ClassGuid +4, DevInst +20, Reserved +24
void I_setupapi_dll_SetupDiEnumDeviceInfo(CPU *c) {
    if (A0 != MON_DEVSET || (uint32_t)A1 != 0 || !A2) { set_last_error(259); RET(0); return; }     // ERROR_NO_MORE_ITEMS
    wr32(A2 + 20, MON_DEVINST);
    RET(1);
}
void I_setupapi_dll_SetupDiOpenDevRegKey(CPU *c) {
    if (A0 == MON_DEVSET) { RET(MON_REGKEY); return; }
    set_last_error(6); RET(INVALID_HANDLE);
}
// CM_Get_Device_IDW(devinst, buffer, length in characters, flags)
void I_setupapi_dll_CM_Get_Device_IDW(CPU *c) {
    if ((uint32_t)A0 != MON_DEVINST || !A1) { RET(0xD); return; }                                 // CR_NO_SUCH_DEVNODE
    mon_put_w(A1, "DISPLAY\\APP0000\\4&0&0&UID0", (uint32_t)A2);
    RET(0);
}
// RegEnumValueW(key, index, name, &name length, reserved, &type, data, &data size): the monitor's key has "EDID"
void I_advapi32_dll_RegEnumValueW(CPU *c) {
    uint64_t name = A2, nlen = A3, type = AN(5), data = AN(6), dlen = AN(7);
    if (A0 != MON_REGKEY || (uint32_t)A1 != 0 || !name || !nlen || rd32(nlen) < 5) { RET(259); return; }     // ERROR_NO_MORE_ITEMS
    uint8_t e[128] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
    uint32_t w = 1920, h = 1080;
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (m) { w = (uint32_t)CGDisplayModeGetPixelWidth(m); h = (uint32_t)CGDisplayModeGetPixelHeight(m); CGDisplayModeRelease(m); }
    if (w > 4095) w = 4095;
    if (h > 4095) h = 4095;
    CGSize mm = CGDisplayScreenSize(CGMainDisplayID());
    e[21] = (uint8_t)(mm.width / 10 > 255 ? 255 : mm.width / 10); e[22] = (uint8_t)(mm.height / 10 > 255 ? 255 : mm.height / 10);
    e[54 + 2] = (uint8_t)w; e[54 + 4] = (uint8_t)(w >> 8 << 4); e[54 + 5] = (uint8_t)h; e[54 + 7] = (uint8_t)(h >> 8 << 4);
    mon_put_w(name, "EDID", 5); wr32(nlen, 4);
    if (type) wr32(type, 3);                                                                        // REG_BINARY
    if (dlen) { uint32_t have = rd32(dlen); wr32(dlen, sizeof e); if (data && have < sizeof e) { RET(234); return; } }   // ERROR_MORE_DATA
    if (data) memcpy(PTR(data), e, sizeof e);
    RET(0);
}
void I_setupapi_dll_SetupDiGetClassDevsW(CPU *c) { set_last_error(13); RET(INVALID_HANDLE); }      // ERROR_INVALID_DATA
void I_setupapi_dll_SetupDiGetClassDevsA(CPU *c) { set_last_error(13); RET(INVALID_HANDLE); }
void I_setupapi_dll_SetupDiEnumDeviceInterfaces(CPU *c) { set_last_error(259); RET(0); }
void I_setupapi_dll_SetupDiGetDeviceInterfaceDetailW(CPU *c) { set_last_error(6); RET(0); }
void I_setupapi_dll_SetupDiGetDevicePropertyW(CPU *c) { set_last_error(6); RET(0); }
void I_setupapi_dll_SetupDiGetDeviceRegistryPropertyW(CPU *c) { set_last_error(6); RET(0); }
void I_setupapi_dll_SetupDiDestroyDeviceInfoList(CPU *c) { RET(1); }
void I_setupapi_dll_SetupGetInfDriverStoreLocationW(CPU *c) { set_last_error(2); RET(0); }
#define CR_NO_SUCH_DEVNODE 13u
void I_setupapi_dll_CM_Locate_DevNodeW(CPU *c) { RET(CR_NO_SUCH_DEVNODE); }
void I_setupapi_dll_CM_Get_Device_ID_List_SizeW(CPU *c) { if (A0) wr32(A0, 1); RET(0); }   // an empty list: its terminator
void I_setupapi_dll_CM_Get_Device_ID_ListW(CPU *c) { if (A1 && (uint32_t)A2) wr16(A1, 0); RET(0); }
void I_cfgmgr32_dll_CM_Get_DevNode_PropertyW(CPU *c) { RET(CR_NO_SUCH_DEVNODE); }
void I_cfgmgr32_dll_CM_MapCrToWin32Err(CPU *c) { RET((uint32_t)A0 ? (uint32_t)A1 : 0); }
void I_hid_dll_HidD_GetHidGuid(CPU *c) {   // {4D1E55B2-F16F-11CF-88CB-001111000030}
    static const uint8_t g[16] = { 0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 };
    memcpy(PTR(A0), g, 16);
}
void I_hid_dll_HidD_GetAttributes(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetPreparsedData(CPU *c) { RET(0); }
void I_hid_dll_HidD_FreePreparsedData(CPU *c) { RET(1); }
void I_hid_dll_HidD_GetFeature(CPU *c) { RET(0); }
void I_hid_dll_HidD_SetFeature(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetManufacturerString(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetProductString(CPU *c) { RET(0); }
void I_hid_dll_HidD_GetSerialNumberString(CPU *c) { RET(0); }
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xC0110001u
void I_hid_dll_HidP_GetCaps(CPU *c) { RET(HIDP_STATUS_INVALID_PREPARSED_DATA); }
void I_hid_dll_HidP_GetValueCaps(CPU *c) { RET(HIDP_STATUS_INVALID_PREPARSED_DATA); }

// ---------------- DirectSound (ordinals): no DirectSound devices; audio goes through XAudio2 / WASAPI ----------------
#define DSERR_NODRIVER 0x88780078u
void I_dsound_dll__1(CPU *c) { if (A1) wr64(A1, 0); RET(DSERR_NODRIVER); }    // DirectSoundCreate
void I_dsound_dll__3(CPU *c) { RET(0); }                                      // DirectSoundEnumerateW: no devices reported
void I_dsound_dll__6(CPU *c) { if (A1) wr64(A1, 0); RET(DSERR_NODRIVER); }    // DirectSoundCaptureCreate
void I_dsound_dll__8(CPU *c) { RET(0); }                                      // DirectSoundCaptureEnumerateW
void I_dsound_dll__11(CPU *c) { if (A1) wr64(A1, 0); RET(DSERR_NODRIVER); }   // DirectSoundCreate8
void I_dsound_dll__12(CPU *c) { if (A1) wr64(A1, 0); RET(DSERR_NODRIVER); }   // DirectSoundCaptureCreate8

// ---------------- network bits ----------------
void I_winhttp_dll_WinHttpGetDefaultProxyConfiguration(CPU *c) { if (A0) memset(PTR(A0), 0, 24); RET(1); }   // no proxy
void I_winhttp_dll_WinHttpGetIEProxyConfigForCurrentUser(CPU *c) { if (A0) memset(PTR(A0), 0, 32); RET(1); }
void I_iphlpapi_dll_IcmpCreateFile(CPU *c) { set_last_error(50); RET(INVALID_HANDLE); }
void I_iphlpapi_dll_IcmpCloseHandle(CPU *c) { RET(1); }
void I_iphlpapi_dll_IcmpSendEcho(CPU *c) { set_last_error(50); RET(0); }
void I_wintrust_dll_WinVerifyTrust(CPU *c) { RET(0x800B0100u); }   // TRUST_E_NOSIGNATURE: nothing here is Authenticode-signed

// ---------------- msvcp140 ----------------
void I_msvcp140_dll__Thrd_hardware_concurrency(CPU *c) { RET(rt_ncpu()); }

// ---------------- calling another shim with stack arguments ----------------
// Shims read arguments 4 and up from the guest stack (AN). To forward to one with different stack arguments, a frame
// is built below the caller's: [return address][32 bytes of shadow space][arguments 4..].
static void call_shim(CPU *c, void (*fn)(CPU *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, int nstack, const uint64_t *stack) {
    uint64_t rsp = c->rsp;
    c->rsp = (rsp - 8 * (uint64_t)(6 + nstack)) & ~15ull; c->rsp -= 8;
    wr64(c->rsp, rd64(rsp));
    for (int i = 0; i < nstack; i++) wr64(c->rsp + 8 + 8 * (uint64_t)(4 + i), stack[i]);
    c->rcx = a0; c->rdx = a1; c->r8 = a2; c->r9 = a3;
    fn(c);
    c->rsp = rsp;
}

// ---------------- kernel32: more files ----------------
// CreateFile2(name, access, share, disposition, CREATEFILE2_EXTENDED_PARAMETERS *): CreateFileW with the attributes
// and flags from the parameter block { dwSize, dwFileAttributes, dwFileFlags, dwSecurityQosFlags, lpSecurityAttributes,
// hTemplateFile }
void I_kernel32_dll_CreateFileW(CPU *c);
void I_kernel32_dll_CreateFile2(CPU *c) {
    uint64_t p = AN(4);
    uint64_t st[3] = { (uint32_t)A3, p ? (rd32(p + 4) | rd32(p + 8)) : 0x80, 0 };
    call_shim(c, I_kernel32_dll_CreateFileW, A0, A1, A2, 0, 3, st);
}
// CreateFileMappingW(file, security, protect, sizeHigh, sizeLow, name)
void I_kernel32_dll_CreateFileMappingA(CPU *c);
void I_kernel32_dll_CreateFileMappingW(CPU *c) {
    char *name = AN(5) ? w16_to_utf8(PTR(AN(5))) : NULL;
    uint64_t st[2] = { AN(4), G(name) };
    call_shim(c, I_kernel32_dll_CreateFileMappingA, A0, A1, A2, A3, 2, st);
    free(name);
}
void I_kernel32_dll_FlushViewOfFile(CPU *c) { RET(1); }
void I_kernel32_dll_GetOverlappedResult(CPU *c);
void I_kernel32_dll_GetOverlappedResultEx(CPU *c) { c->r9 = (uint32_t)A3 != 0; I_kernel32_dll_GetOverlappedResult(c); }   // (file, ovl, *bytes, ms, alertable)
void I_kernel32_dll_GetFinalPathNameByHandleW(CPU *c) { set_last_error(50); RET(0); }
void I_kernel32_dll_ReOpenFile(CPU *c) { set_last_error(50); RET(INVALID_HANDLE); }
void I_kernel32_dll_CreatePipe(CPU *c) { set_last_error(50); RET(0); }
void I_kernel32_dll_GetThreadContext(CPU *c) { set_last_error(50); RET(0); }
// ReplaceFileW(replaced, replacement, backup, flags, ...): the replacement takes the replaced file's name
void I_kernel32_dll_ReplaceFileW(CPU *c) {
    char *a = w16_to_utf8(PTR(A0)), *b = w16_to_utf8(PTR(A1));
    char *ha = rt_host_path(a), *hb = rt_host_path(b);
    int ok = ha && hb && !rename(hb, ha);
    if (!ok) set_last_error(1176);   // ERROR_UNABLE_TO_MOVE_REPLACEMENT
    free(ha); free(hb); free(a); free(b);
    RET(ok);
}

// ---------------- C runtime: threads, files, errors ----------------
// _beginthread(start, stack, arg): a thread whose function returns nothing; -1 on failure
void I_kernel32_dll_CreateThread(CPU *c);
CRT(runtime, _beginthread) {
    uint64_t st[2] = { 0, 0 };
    call_shim(c, I_kernel32_dll_CreateThread, 0, (uint32_t)A1, A0, A2, 2, st);
    if (!c->rax) RET(~0ull);
}
CRT(runtime, _endthread) { I_kernel32_dll_ExitThread(c); }
CRT(runtime, __sys_nerr) { static int32_t n = 43; RET(G(&n)); }
CRT(runtime, __sys_errlist) {
    static uint64_t list[43]; static char text[43][64];
    if (!list[0]) for (int i = 42; i >= 0; i--) { snprintf(text[i], sizeof text[i], "%s", strerror(i)); list[i] = G(text[i]); }
    RET(G(list));
}
CRT(environment, _putenv) { RET(0); }
CRT(filesystem, _lock_file) {}
CRT(filesystem, _unlock_file) {}
void I_vcruntime140_dll__set_purecall_handler(CPU *c) { RET(0); }
// __current_exception() / __current_exception_context(): the per-thread slots of the exception being handled
void I_vcruntime140_dll___current_exception(CPU *c) { static __thread uint64_t slot; RET(G(&slot)); }
void I_vcruntime140_dll___current_exception_context(CPU *c) { static __thread uint64_t slot; RET(G(&slot)); }

// ---------------- ole32 / oleaut32 ----------------
void I_ole32_dll_OleInitialize(CPU *c) { RET(0); }
void I_ole32_dll_OleUninitialize(CPU *c) {}
void I_ole32_dll_RegisterDragDrop(CPU *c) { RET(0); }
void I_ole32_dll_RevokeDragDrop(CPU *c) { RET(0); }
void I_ole32_dll_ReleaseStgMedium(CPU *c) {}
void I_ole32_dll_PropVariantClear(CPU *c) { if (A0) memset(PTR(A0), 0, 24); RET(0); }
void I_ole32_dll_PropVariantCopy(CPU *c) { memcpy(PTR(A0), PTR(A1), 24); RET(0); }
// StringFromGUID2(guid, buf, cch): "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}", 39 characters with the terminator
void I_ole32_dll_StringFromGUID2(CPU *c) {
    const uint8_t *g = PTR(A0); char s[40];
    if ((int32_t)A2 < 39) { RET(0); return; }
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(A0), rd16(A0 + 4), rd16(A0 + 6),
             g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    for (int i = 0; i < 39; i++) wr16(A1 + 2 * (uint64_t)i, (uint16_t)s[i]);
    RET(39);
}
// IIDFromString(string, iid): the same form back
void I_ole32_dll_IIDFromString(CPU *c) {
    char s[64]; narrow_num(A0, s, sizeof s);
    unsigned d1, d2, d3, b[8];
    if (sscanf(s, "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", &d1, &d2, &d3, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]) != 11) {
        RET(0x800401F3u); return;   // CO_E_CLASSSTRING
    }
    wr32(A1, d1); wr16(A1 + 4, (uint16_t)d2); wr16(A1 + 6, (uint16_t)d3);
    for (int i = 0; i < 8; i++) wr8(A1 + 8 + (uint64_t)i, (uint8_t)b[i]);
    RET(0);
}
// BSTR: a UTF-16 string with its byte length in the 4 bytes before it
void I_oleaut32_dll__2(CPU *c) {   // SysAllocString(wstr)
    if (!A0) { RET(0); return; }
    size_t n = w16len(PTR(A0)) * 2; uint8_t *p = malloc(n + 6);
    *(uint32_t *)p = (uint32_t)n; memcpy(p + 4, PTR(A0), n + 2);
    RET(G(p + 4));
}
void I_oleaut32_dll__6(CPU *c) { if (A0) free((uint8_t *)PTR(A0) - 4); }   // SysFreeString(bstr)
void I_oleaut32_dll__10(CPU *c) { memcpy(PTR(A0), PTR(A1), 24); RET(0); }  // VariantCopy(dst, src): by value
void I_oleaut32_dll__26(CPU *c) { RET(E_FAIL); }                           // SafeArrayPutElement
void I_oleaut32_dll__411(CPU *c) { RET(0); }                               // SafeArrayCreateVector: no array

// ---------------- user32: menus, dialogs, drawing, touch, raw input lists ----------------
void I_user32_dll_SystemParametersInfoW(CPU *c) { set_last_error(87); RET(0); }
void I_user32_dll_GetKeyboardLayoutList(CPU *c) { if ((int32_t)A0 > 0 && A1) wr64(A1, 0x04090409); RET(1); }   // US English
void I_user32_dll_ActivateKeyboardLayout(CPU *c) { RET(0x04090409); }
// EnumDisplayDevicesW(device, index, DISPLAY_DEVICEW*, flags): one adapter with one monitor, as EnumDisplayDevicesA.
// DISPLAY_DEVICEW: cb +0, DeviceName[32] +4, DeviceString[128] +68, StateFlags +324, DeviceID[128] +328, DeviceKey[128] +584.
// (Unreal builds its monitor list from this, and a game may offer HDR only on the monitor flagged as primary.)
static void ddw_put(uint64_t at, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) wr16(at + 2 * i, (uint8_t)s[i]); wr16(at + 2 * i, 0); }
void I_user32_dll_EnumDisplayDevicesW(CPU *c) {
    uint64_t d = A2;
    if ((uint32_t)A1 != 0 || !d) { RET(0); return; }
    uint32_t cb = rd32(d); if (cb < 328) { RET(0); return; }
    memset(PTR(d + 4), 0, cb - 4);
    ddw_put(d + 4, A0 ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1", 32);
    ddw_put(d + 68, A0 ? "Built-in Display" : "Apple GPU", 128);
    wr32(d + 324, A0 ? 0x3 : 0x5);   // monitor: ACTIVE | ATTACHED; adapter: ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
    if (cb >= 584) ddw_put(d + 328, A0 ? "MONITOR\\APP0000\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000" : "PCI\\VEN_106B", 128);
    RET(1);
}
void I_user32_dll_GetRawInputDeviceList(CPU *c) { if (A1) wr32(A1, 0); RET(0); }
void I_user32_dll_GetRawInputDeviceInfoA(CPU *c) { set_last_error(6); RET(0xFFFFFFFFu); }
void I_user32_dll_RegisterTouchWindow(CPU *c) { RET(0); }
void I_user32_dll_GetTouchInputInfo(CPU *c) { RET(0); }
void I_user32_dll_CloseTouchInputHandle(CPU *c) { RET(0); }
void I_user32_dll_LoadImageW(CPU *c) { RET(0); }
void I_user32_dll_FlashWindowEx(CPU *c) { RET(0); }
void I_user32_dll_SetWindowDisplayAffinity(CPU *c) { RET(1); }
void I_user32_dll_GetWindowDisplayAffinity(CPU *c) { if (A1) wr32(A1, 0); RET(1); }
void I_user32_dll_GetProcessWindowStation(CPU *c) { RET(0x57530001); }
// GetUserObjectInformationW(obj, index, buf, n, *needed): UOI_FLAGS (1): a visible window station; UOI_NAME (2)
void I_user32_dll_GetUserObjectInformationW(CPU *c) {
    uint32_t idx = (uint32_t)A1, n = (uint32_t)A3; uint64_t need = AN(4);
    if (idx == 1) { if (need) wr32(need, 12); if (n < 12) { set_last_error(122); RET(0); return; } wr32(A2, 0); wr32(A2 + 4, 0); wr32(A2 + 8, 1); RET(1); return; }
    if (idx == 2) { uint32_t r = put_text(A2, n / 2, "WinSta0", 1); if (need) wr32(need, 16); if (r >= n / 2) { set_last_error(122); RET(0); return; } RET(1); return; }
    set_last_error(87); RET(0);
}
void I_user32_dll_AllowSetForegroundWindow(CPU *c) { RET(1); }
void I_user32_dll_CreatePopupMenu(CPU *c) { RET(0); }
void I_user32_dll_DeleteMenu(CPU *c) { RET(0); }
void I_user32_dll_EnableMenuItem(CPU *c) { RET(0xFFFFFFFFu); }
void I_user32_dll_GetSystemMenu(CPU *c) { RET(0); }
void I_user32_dll_InsertMenuItemW(CPU *c) { RET(0); }
void I_user32_dll_TrackPopupMenu(CPU *c) { RET(0); }
void I_user32_dll_DrawIconEx(CPU *c) { RET(1); }
void I_user32_dll_DrawStateW(CPU *c) { RET(1); }
void I_user32_dll_DrawTextW(CPU *c) { RET(0); }
void I_user32_dll_FillRect(CPU *c) { RET(1); }
void I_user32_dll_GetDCEx(CPU *c) { RET(0); }
void I_user32_dll_GetDlgItemTextW(CPU *c) { if (A2 && (int32_t)A3 > 0) wr16(A2, 0); RET(0); }
void I_user32_dll_SetDlgItemTextW(CPU *c) { RET(0); }
void I_user32_dll_IsDialogMessageW(CPU *c) { RET(0); }
void I_user32_dll_EnumChildWindows(CPU *c) { RET(1); }
void I_user32_dll_GetMessageExtraInfo(CPU *c) { RET(0); }
void I_user32_dll_RegisterHotKey(CPU *c) { RET(0); }
void I_user32_dll_UnregisterHotKey(CPU *c) { RET(0); }
void I_user32_dll_SendInput(CPU *c) { RET(0); }
void I_user32_dll_SetWindowRgn(CPU *c) { RET(1); }
// MsgWaitForMultipleObjects(n, handles, waitAll, ms, wakeMask): waits on the handles in slices of 10 ms and reports
// "input available" (WAIT_OBJECT_0 + n) at the end of a slice, so the caller's message loop keeps turning
void I_user32_dll_MsgWaitForMultipleObjects(CPU *c) {
    uint32_t n = (uint32_t)A0, ms = (uint32_t)A3;
    uint64_t hs[64]; if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++) hs[i] = rd64(A1 + 8 * (uint64_t)i);
    uint32_t slice = ms < 10 ? ms : 10;
    uint32_t r = n ? h_wait((int)n, hs, (uint32_t)A2 != 0, slice) : 0x102;
    if (!n && slice) usleep(slice * 1000);
    RET(r == 0x102 ? (ms <= slice ? 0x102 : n) : r);
}

// ---------------- gdi32: nothing is drawn with GDI ----------------
void I_gdi32_dll_CombineRgn(CPU *c) { RET(1); }   // NULLREGION
void I_gdi32_dll_CreateFontIndirectW(CPU *c) { RET(0); }
void I_gdi32_dll_CreateFontW(CPU *c) { RET(0); }
void I_gdi32_dll_GetObjectW(CPU *c) { RET(0); }
void I_gdi32_dll_GetTextExtentPoint32W(CPU *c) { if (A3) wr64(A3, 0); RET(1); }
void I_gdi32_dll_SetBkMode(CPU *c) { RET(1); }
void I_gdi32_dll_SetTextAlign(CPU *c) { RET(0); }
void I_gdi32_dll_TextOutW(CPU *c) { RET(1); }
void I_gdi32_dll_ExtTextOutW(CPU *c) { RET(1); }
void I_gdi32_dll_MoveToEx(CPU *c) { RET(1); }
void I_gdi32_dll_LineTo(CPU *c) { RET(1); }
void I_gdi32_dll_Polygon(CPU *c) { RET(1); }
void I_gdi32_dll_Rectangle(CPU *c) { RET(1); }
void I_gdi32_dll_RoundRect(CPU *c) { RET(1); }

// ---- steam_api64 game-server entry points (delay-loaded by Unreal's OnlineSubsystemSteam): no server here
void I_steam_api64_dll_SteamGameServer_GetHSteamUser(CPU *c) { RET(0); }
void I_steam_api64_dll_SteamInternal_GameServer_Init(CPU *c) { RET(0); }
void I_steam_api64_dll_SteamGameServer_Shutdown(CPU *c) { RET(0); }
void I_steam_api64_dll_SteamGameServer_RunCallbacks(CPU *c) { RET(0); }
void I_steam_api64_dll_SteamAPI_RestartAppIfNecessary(CPU *c) { RET(0); }
