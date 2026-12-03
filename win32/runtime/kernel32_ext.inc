// kernel32 for runtimes such as Mono that the 32-bit games before it never needed: wide-character (W) file and
// synchronization calls, TLS, interlocked operations, heaps, the environment, locale and code pages, the console,
// memory queries, handles of the current thread. Included by kernel32.c (it shares the handle table).
#include <wctype.h>
#include <sys/time.h>
#include <sys/resource.h>

extern char **environ;
static void wtou(uint32_t w, char *out, size_t n) { if (w) w_to_utf8(gp(w), out, n); else if (n) out[0] = 0; }
static void wpath(uint32_t w, char *out, size_t n) { char u[1024]; wtou(w, u, sizeof u); rt_host_path(u, out, n); }
// a string into a guest buffer of n characters: returns its length, or the size needed (with the 0) if it does not fit
static uint32_t put_a(uint32_t buf, uint32_t n, const char *s) {
    uint32_t len = (uint32_t)strlen(s);
    if (len + 1 > n) return len + 1;
    memcpy(G2H(buf), s, len + 1);
    return len;
}
static uint32_t put_w(uint32_t buf, uint32_t n, const char *s) {
    uint16_t w[2048]; utf8_to_w(s, w, 2048);
    uint32_t len = (uint32_t)w_len(w);
    if (len + 1 > n) return len + 1;
    memcpy(G2H(buf), w, 2 * (len + 1));
    return len;
}

// ---------------- errors, versions, misc ----------------
SHIM(kernel32_SetLastError, 1) { LAST_ERROR = ARG(0); return 0; }
SHIM(kernel32_GetVersion, 0) { return 0x1DB10106u; }   // Windows 7 SP1 (6.1.7601)
SHIM(kernel32_GetVersionExW, 1) {
    uint32_t v = ARG(0), size = rd32(v);
    wr32(v + 4, 6); wr32(v + 8, 1); wr32(v + 12, 7601); wr32(v + 16, 2);
    memset(G2H(v + 20), 0, 256); put_w(v + 20, 128, "Service Pack 1");
    if (size >= 284) { wr16(v + 276, 1); wr16(v + 278, 0); wr16(v + 280, 0x100); wr8(v + 282, 1); wr8(v + 283, 0); }
    return 1;
}
SHIM(kernel32_GetVersionExA, 1) {
    uint32_t v = ARG(0), size = rd32(v);
    wr32(v + 4, 6); wr32(v + 8, 1); wr32(v + 12, 7601); wr32(v + 16, 2);
    memset(G2H(v + 20), 0, 128); put_a(v + 20, 128, "Service Pack 1");
    if (size >= 156) { wr16(v + 148, 1); wr16(v + 150, 0); wr16(v + 152, 0x100); wr8(v + 154, 1); wr8(v + 155, 0); }
    return 1;
}
SHIM(kernel32_IsDebuggerPresent, 0) { return 0; }
SHIM(kernel32_EncodePointer, 1) { return ARG(0); }
SHIM(kernel32_DecodePointer, 1) { return ARG(0); }
SHIM(kernel32_SetErrorMode, 1) { static uint32_t mode; uint32_t old = mode; mode = ARG(0); return old; }
SHIM(kernel32_SetHandleCount, 1) { return ARG(0); }
SHIM(kernel32_OutputDebugStringW, 1) { char s[1024]; wtou(ARG(0), s, sizeof s); rt_log("[debug] %s", s); return 0; }
SHIM(kernel32_OutputDebugStringA, 1) { rt_log("[debug] %s", STR(0) ? STR(0) : ""); return 0; }
// FormatMessage(flags, source, id, lang, buffer, size, args): system messages are "Windows error <id>." (the
// text matters to nobody, but runtimes assert that one comes back); FORMAT_MESSAGE_ALLOCATE_BUFFER (0x100) stores
// a LocalAlloc'ed buffer through `buffer`
static uint32_t format_message(CPU *c, int wide) {
    uint32_t flags = ARG(0), id = ARG(2), buf = ARG(4), n = ARG(5);
    if (!(flags & 0x1000)) { LAST_ERROR = 317; return 0; }   // only FORMAT_MESSAGE_FROM_SYSTEM
    char msg[64]; snprintf(msg, sizeof msg, "Windows error %u.", id);
    uint32_t len = (uint32_t)strlen(msg), unit = wide ? 2 : 1;
    if (flags & 0x100) {
        uint32_t p = gcalloc(len + 1 > n ? len + 1 : n, unit);
        if (wide) put_w(p, len + 1, msg); else put_a(p, len + 1, msg);
        wr32(buf, p);
        return len;
    }
    if (len + 1 > n) { LAST_ERROR = 122; return 0; }
    if (wide) put_w(buf, n, msg); else put_a(buf, n, msg);
    return len;
}
SHIM(kernel32_FormatMessageW, 7) { return format_message(c, 1); }
SHIM(kernel32_FormatMessageA, 7) { return format_message(c, 0); }
SHIM(kernel32_UnhandledExceptionFilter, 1) { return 0; }   // EXCEPTION_CONTINUE_SEARCH
SHIM(kernel32_GetTickCount, 0) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}
SHIM(kernel32_GetComputerNameW, 2) {
    uint32_t n = rd32(ARG(1)); uint32_t r = put_w(ARG(0), n, "MAC");
    if (r >= n) { wr32(ARG(1), r); LAST_ERROR = 111; return 0; }
    wr32(ARG(1), r); return 1;
}
SHIM(kernel32_GetSystemDirectoryA, 2) { return put_a(ARG(0), ARG(1), "C:\\windows\\system32"); }
SHIM(kernel32_GetSystemDirectoryW, 2) { return put_w(ARG(0), ARG(1), "C:\\windows\\system32"); }
SHIM(kernel32_GetWindowsDirectoryW, 2) { return put_w(ARG(0), ARG(1), "C:\\windows"); }
SHIM(kernel32_GetDriveTypeA, 1) { return 3; }   // DRIVE_FIXED
SHIM(kernel32_GetDriveTypeW, 1) { return 3; }
SHIM(kernel32_GetLogicalDriveStringsW, 2) {
    static const uint16_t d[] = {'C', ':', '\\', 0, 0};
    if (ARG(0) < 5) return 5;
    memcpy(G2H(ARG(1)), d, sizeof d); return 4;
}
SHIM(kernel32_GetVolumeInformationW, 8) {
    if (ARG(1) && ARG(2)) put_w(ARG(1), ARG(2), "Macintosh HD");
    if (ARG(3)) wr32(ARG(3), 0x12345678u);
    if (ARG(4)) wr32(ARG(4), 255);
    if (ARG(5)) wr32(ARG(5), 0x3);
    if (ARG(6) && ARG(7)) put_w(ARG(6), ARG(7), "NTFS");
    return 1;
}
SHIM(kernel32_GetDiskFreeSpaceExW, 4) {
    struct statfs s; if (statfs(rt_data_dir[0] ? rt_data_dir : ".", &s)) return 0;
    uint64_t freeb = (uint64_t)s.f_bavail * s.f_bsize, tot = (uint64_t)s.f_blocks * s.f_bsize;
    if (ARG(1)) wr64(ARG(1), freeb);
    if (ARG(2)) wr64(ARG(2), tot);
    if (ARG(3)) wr64(ARG(3), freeb);
    return 1;
}

// ---------------- interlocked ----------------
SHIM(kernel32_InterlockedIncrement, 1) { return __atomic_add_fetch((uint32_t *)G2H(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedDecrement, 1) { return __atomic_sub_fetch((uint32_t *)G2H(ARG(0)), 1, __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchange, 2) { return __atomic_exchange_n((uint32_t *)G2H(ARG(0)), ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedExchangeAdd, 2) { return __atomic_fetch_add((uint32_t *)G2H(ARG(0)), ARG(1), __ATOMIC_SEQ_CST); }
SHIM(kernel32_InterlockedCompareExchange, 3) {
    uint32_t expected = ARG(2);
    __atomic_compare_exchange_n((uint32_t *)G2H(ARG(0)), &expected, ARG(1), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// ---------------- TLS ----------------
// TlsGetValue's slots live where Windows keeps them, in the TEB (64 at +0xE10, the rest in the expansion array that
// +0xF94 points to): code generated by Mono reads them straight from fs:
#define TLS_MAX (64 + 1024)
static uint8_t tls_used[TLS_MAX];
static pthread_mutex_t tls_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t tls_slot(uint32_t i, int create) {
    uint32_t teb = rt_thread()->teb;
    if (i < 64) return teb + 0xE10 + 4 * i;
    uint32_t ex = rd32(teb + 0xF94);
    if (!ex) { if (!create) return 0; ex = gcalloc(1024, 4); wr32(teb + 0xF94, ex); }
    return ex + 4 * (i - 64);
}
// Pinned slots (rt_tls_pin): a TlsAlloc returning to `ret` gets `slot`, and the other TlsAllocs leave those slots
// alone. Code compiled ahead of time can have a slot's index built in (Mono's AOT code reads its current thread from
// fs:[0x18] + 0xE10 + 4 * index, the index it had when it compiled), so the runtime must hand out the same one.
#define TLS_PINS 32
static struct { uint32_t ret, slot; } tls_pins[TLS_PINS];
static int ntls_pins;
static uint8_t tls_pinned[TLS_MAX];
void rt_tls_pin(uint32_t ret, uint32_t slot) {
    if (ntls_pins == TLS_PINS || slot >= TLS_MAX) rt_fatal("rt_tls_pin: too many pins or slot %u", slot);
    tls_pins[ntls_pins].ret = ret; tls_pins[ntls_pins].slot = slot; ntls_pins++;
    tls_pinned[slot] = 1;
}
SHIM(kernel32_TlsAlloc, 0) {
    uint32_t ra = rd32(c->esp), got = 0xFFFFFFFFu;
    pthread_mutex_lock(&tls_mu);
    for (int k = 0; k < ntls_pins; k++) if (tls_pins[k].ret == ra && !tls_used[tls_pins[k].slot]) { got = tls_pins[k].slot; break; }
    if (got == 0xFFFFFFFFu) for (uint32_t i = 0; i < TLS_MAX; i++) if (!tls_used[i] && !tls_pinned[i]) { got = i; break; }
    if (got != 0xFFFFFFFFu) tls_used[got] = 1;
    pthread_mutex_unlock(&tls_mu);
    if (got == 0xFFFFFFFFu) { LAST_ERROR = 8; return 0xFFFFFFFFu; }   // TLS_OUT_OF_INDEXES
    wr32(tls_slot(got, 1), 0);
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_TLS_TRACE") != NULL;
    if (trace) rt_log("[k32] TlsAlloc -> %u (from 0x%x, module 0x%x)", got, ra, rt_module_of(ra));
    return got;
}
SHIM(kernel32_TlsFree, 1) { if (ARG(0) < TLS_MAX) tls_used[ARG(0)] = 0; return 1; }
SHIM(kernel32_TlsGetValue, 1) {
    uint32_t s = ARG(0) < TLS_MAX ? tls_slot(ARG(0), 0) : 0;
    LAST_ERROR = 0;
    return s ? rd32(s) : 0;
}
SHIM(kernel32_TlsSetValue, 2) {
    if (ARG(0) >= TLS_MAX) { LAST_ERROR = 87; return 0; }
    wr32(tls_slot(ARG(0), 1), ARG(1)); return 1;
}
// fiber-local storage as plain TLS (no fibers here)
SHIM(kernel32_FlsAlloc, 1) { pthread_mutex_lock(&tls_mu);
    for (uint32_t i = 0; i < TLS_MAX; i++) if (!tls_used[i] && !tls_pinned[i]) { tls_used[i] = 1; pthread_mutex_unlock(&tls_mu); wr32(tls_slot(i, 1), 0); return i; }
    pthread_mutex_unlock(&tls_mu); return 0xFFFFFFFFu; }
SHIM(kernel32_FlsFree, 1) { if (ARG(0) < TLS_MAX) tls_used[ARG(0)] = 0; return 1; }
SHIM(kernel32_FlsGetValue, 1) { uint32_t s = ARG(0) < TLS_MAX ? tls_slot(ARG(0), 0) : 0; return s ? rd32(s) : 0; }
SHIM(kernel32_FlsSetValue, 2) { if (ARG(0) >= TLS_MAX) return 0; wr32(tls_slot(ARG(0), 1), ARG(1)); return 1; }

// ---------------- heaps and local memory ----------------
SHIM(kernel32_HeapCreate, 3) { static uint32_t next = 0x00360000u; uint32_t h = next; next += 0x10000; return h; }
SHIM(kernel32_HeapDestroy, 1) { return 1; }
SHIM(kernel32_HeapSize, 3) { return gmsize(ARG(2)); }
SHIM(kernel32_HeapReAlloc, 4) {
    uint32_t p = ARG(2), n = ARG(3), old = gmsize(p);
    if (ARG(1) & 0x10) { LAST_ERROR = 8; return n <= old ? p : 0; }   // HEAP_REALLOC_IN_PLACE_ONLY
    uint32_t q = grealloc(p, n);
    if (q && (ARG(1) & 8) && n > old) memset(G2H(q + old), 0, n - old);
    return q;
}
SHIM(kernel32_HeapValidate, 3) { return 1; }
SHIM(kernel32_LocalAlloc, 2) { return (ARG(0) & 0x40) ? gcalloc(1, ARG(1)) : gmalloc(ARG(1)); }
SHIM(kernel32_LocalFree, 1) { gfree(ARG(0)); return 0; }
SHIM(kernel32_GlobalReAlloc, 3) { return grealloc(ARG(0), ARG(1)); }

// ---------------- memory ----------------
int rt_vquery(uint32_t addr, uint32_t mbi);   // rt32.c: images by section, the rest from the allocator
SHIM(kernel32_VirtualProtect, 4) {
    if (ARG(3)) wr32(ARG(3), 0x04);   // the old protection: PAGE_READWRITE
    gvm_protect(ARG(0), ARG(1), ARG(2));
    return 1;
}
SHIM(kernel32_VirtualQuery, 3) {
    if (ARG(2) < 28) { LAST_ERROR = 24; return 0; }
    int r = rt_vquery(ARG(0), ARG(1));
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_VQUERY_TRACE") != NULL;
    if (trace) rt_log("[k32] VirtualQuery(0x%x): base 0x%x alloc 0x%x size 0x%x state 0x%x prot 0x%x", ARG(0), rd32(ARG(1)), rd32(ARG(1) + 4), rd32(ARG(1) + 12), rd32(ARG(1) + 16), rd32(ARG(1) + 20));
    return r ? 28 : 0;
}

// ---------------- the environment ----------------
// the guest's own environment: MONO_* (and RT_GUEST_ENV_<NAME>=value, passed as NAME) from the host's
static char **genv; static int ngenv, cap_genv;
static pthread_mutex_t env_mu = PTHREAD_MUTEX_INITIALIZER;
static void env_init(void) {
    if (genv) return;
    cap_genv = 64; genv = calloc((size_t)cap_genv, sizeof *genv);
    for (char **e = environ; *e; e++) {
        if (!strncmp(*e, "MONO_", 5) && ngenv < cap_genv - 1) genv[ngenv++] = strdup(*e);
        else if (!strncmp(*e, "RT_GUEST_ENV_", 13) && ngenv < cap_genv - 1) genv[ngenv++] = strdup(*e + 13);
    }
}
static char *env_find(const char *name, int *idx) {
    size_t l = strlen(name);
    for (int i = 0; i < ngenv; i++) if (!strncasecmp(genv[i], name, l) && genv[i][l] == '=') { if (idx) *idx = i; return genv[i] + l + 1; }
    return NULL;
}
static void env_set(const char *name, const char *val) {
    int i = -1; env_find(name, &i);
    if (i >= 0) { free(genv[i]); if (val) { genv[i] = malloc(strlen(name) + strlen(val) + 2); sprintf(genv[i], "%s=%s", name, val); } else genv[i] = genv[--ngenv]; return; }
    if (!val) return;
    if (ngenv + 1 >= cap_genv) { cap_genv *= 2; genv = realloc(genv, (size_t)cap_genv * sizeof *genv); }
    genv[ngenv] = malloc(strlen(name) + strlen(val) + 2); sprintf(genv[ngenv++], "%s=%s", name, val);
}
SHIM(kernel32_GetEnvironmentVariableA, 3) {
    pthread_mutex_lock(&env_mu); env_init();
    const char *v = env_find(STR(0), NULL); char tmp[4096]; if (v) snprintf(tmp, sizeof tmp, "%s", v);
    pthread_mutex_unlock(&env_mu);
    if (!v) { LAST_ERROR = 203; return 0; }   // ERROR_ENVVAR_NOT_FOUND
    return put_a(ARG(1), ARG(2), tmp);
}
SHIM(kernel32_GetEnvironmentVariableW, 3) {
    char name[256]; wtou(ARG(0), name, sizeof name);
    pthread_mutex_lock(&env_mu); env_init();
    const char *v = env_find(name, NULL); char tmp[4096]; if (v) snprintf(tmp, sizeof tmp, "%s", v);
    pthread_mutex_unlock(&env_mu);
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_ENV_TRACE") != NULL;   // RT_ENV_TRACE=1: the variables the guest asks for
    if (trace) rt_log("[k32] GetEnvironmentVariableW(%s) -> %s", name, v ? tmp : "(not set)");
    if (!v) { LAST_ERROR = 203; return 0; }
    return put_w(ARG(1), ARG(2), tmp);
}
SHIM(kernel32_SetEnvironmentVariableA, 2) {
    pthread_mutex_lock(&env_mu); env_init(); env_set(STR(0), ARG(1) ? STR(1) : NULL); pthread_mutex_unlock(&env_mu);
    return 1;
}
SHIM(kernel32_SetEnvironmentVariableW, 2) {
    char n[256], v[4096]; wtou(ARG(0), n, sizeof n); wtou(ARG(1), v, sizeof v);
    pthread_mutex_lock(&env_mu); env_init(); env_set(n, ARG(1) ? v : NULL); pthread_mutex_unlock(&env_mu);
    return 1;
}
SHIM(kernel32_GetEnvironmentStringsW, 0) {
    pthread_mutex_lock(&env_mu); env_init();
    size_t total = 1;
    for (int i = 0; i < ngenv; i++) total += strlen(genv[i]) + 1;
    uint32_t b = gcalloc((uint32_t)total, 2), o = b;
    for (int i = 0; i < ngenv; i++) { uint16_t w[4096]; utf8_to_w(genv[i], w, 4096); size_t l = w_len(w); memcpy(G2H(o), w, 2 * l); o += 2 * (uint32_t)(l + 1); }
    pthread_mutex_unlock(&env_mu);
    return b;
}
SHIM(kernel32_GetEnvironmentStringsA, 0) {
    pthread_mutex_lock(&env_mu); env_init();
    size_t total = 1;
    for (int i = 0; i < ngenv; i++) total += strlen(genv[i]) + 1;
    uint32_t b = gcalloc((uint32_t)total, 1), o = b;
    for (int i = 0; i < ngenv; i++) { size_t l = strlen(genv[i]); memcpy(G2H(o), genv[i], l); o += (uint32_t)(l + 1); }
    pthread_mutex_unlock(&env_mu);
    return b;
}
SHIM(kernel32_FreeEnvironmentStringsW, 1) { gfree(ARG(0)); return 1; }
SHIM(kernel32_FreeEnvironmentStringsA, 1) { gfree(ARG(0)); return 1; }

// ---------------- code pages and locale ----------------
SHIM(kernel32_GetACP, 0) { return 1252; }
SHIM(kernel32_GetOEMCP, 0) { return 437; }
SHIM(kernel32_GetConsoleCP, 0) { return 437; }
SHIM(kernel32_GetConsoleOutputCP, 0) { return 437; }
SHIM(kernel32_IsValidCodePage, 1) { uint32_t cp = ARG(0); return cp == 1252 || cp == 437 || cp == 65001 || cp == 20127 || cp == 28591 || cp == 1200; }
SHIM(kernel32_GetCPInfo, 2) {
    uint32_t i = ARG(1); memset(G2H(i), 0, 18);
    wr32(i, ARG(0) == 65001 ? 4 : 1); wr8(i + 4, '?');
    return 1;
}
SHIM(kernel32_GetUserDefaultLCID, 0) { return 0x0409; }
SHIM(kernel32_GetSystemDefaultLCID, 0) { return 0x0409; }
SHIM(kernel32_GetThreadLocale, 0) { return 0x0409; }
SHIM(kernel32_IsValidLocale, 2) { return 1; }
SHIM(kernel32_EnumSystemLocalesA, 2) { return 1; }
static const char *locale_info(uint32_t type) {
    switch (type & 0xFFFF) {
    case 0x1004: return "1252";            // LOCALE_IDEFAULTANSICODEPAGE
    case 0x000B: return "437";             // LOCALE_IDEFAULTCODEPAGE
    case 0x0001: return "0409";            // LOCALE_ILANGUAGE
    case 0x0002: case 0x1001: return "English";
    case 0x0006: case 0x1002: return "United States";
    case 0x0059: return "en";              // LOCALE_SISO639LANGNAME
    case 0x005A: return "US";              // LOCALE_SISO3166CTRYNAME
    case 0x005C: return "en-US";           // LOCALE_SNAME
    case 0x000E: return ".";               // LOCALE_SDECIMAL
    case 0x000F: return ",";               // LOCALE_STHOUSAND
    case 0x0003: return "ENU";             // LOCALE_SABBREVLANGNAME
    default: return NULL;
    }
}
SHIM(kernel32_GetLocaleInfoA, 4) {
    const char *v = locale_info(ARG(1)); if (!v) { LAST_ERROR = 1004; return 0; }
    if (!ARG(3)) return (uint32_t)strlen(v) + 1;
    uint32_t r = put_a(ARG(2), ARG(3), v); if (r >= ARG(3) + 0u && strlen(v) + 1 > ARG(3)) { LAST_ERROR = 122; return 0; }
    return r + 1;
}
SHIM(kernel32_GetLocaleInfoW, 4) {
    const char *v = locale_info(ARG(1)); if (!v) { LAST_ERROR = 1004; return 0; }
    if (!ARG(3)) return (uint32_t)strlen(v) + 1;
    if (strlen(v) + 1 > ARG(3)) { LAST_ERROR = 122; return 0; }
    return put_w(ARG(2), ARG(3), v) + 1;
}
SHIM(kernel32_WideCharToMultiByte, 8) {
    uint32_t cp = ARG(0), src = ARG(2), dst = ARG(4); int32_t sl = (int32_t)ARG(3), dl = (int32_t)ARG(5);
    const uint16_t *s = gp(src); if (!s) return 0;
    size_t n = sl < 0 ? w_len(s) + 1 : (size_t)sl;
    char *tmp = malloc(n * 4 + 8); size_t k = 0;
    int used = 0;
    if (cp == 65001) {
        uint16_t *z = malloc((n + 1) * 2); memcpy(z, s, n * 2); z[n] = 0;
        w_to_utf8(z, tmp, n * 4 + 8); k = strlen(tmp);
        if (sl < 0 || (n && !s[n - 1])) k++;   // the terminating 0
        free(z);
    } else for (size_t i = 0; i < n; i++) { uint16_t ch = s[i]; if (ch > 0xFF) { ch = '?'; used = 1; } tmp[k++] = (char)ch; }
    if (ARG(7)) wr32(ARG(7), (uint32_t)used);
    if (!dl) { free(tmp); return (uint32_t)k; }
    if ((size_t)dl < k) { free(tmp); LAST_ERROR = 122; return 0; }
    memcpy(G2H(dst), tmp, k);
    free(tmp);
    return (uint32_t)k;
}
SHIM(kernel32_GetStringTypeW, 4) {
    uint32_t type = ARG(0), src = ARG(1), out = ARG(3); int32_t n = (int32_t)ARG(2);
    const uint16_t *s = gp(src); if (n < 0) n = (int32_t)w_len(s) + 1;
    for (int32_t i = 0; i < n; i++) {
        wint_t ch = s[i]; uint16_t f = 0;
        if (type == 1) {   // CT_CTYPE1
            if (iswupper(ch)) f |= 1; if (iswlower(ch)) f |= 2; if (iswdigit(ch)) f |= 4; if (iswspace(ch)) f |= 8;
            if (iswpunct(ch)) f |= 0x10; if (iswcntrl(ch)) f |= 0x20; if (ch == ' ' || ch == '\t') f |= 0x40;
            if (iswxdigit(ch)) f |= 0x80; if (iswalpha(ch)) f |= 0x100; if (ch) f |= 0x200;
        }
        wr16(out + 2 * (uint32_t)i, f);
    }
    return 1;
}
SHIM(kernel32_LCMapStringW, 6) {
    uint32_t flags = ARG(1), src = ARG(2), dst = ARG(4); int32_t n = (int32_t)ARG(3), dn = (int32_t)ARG(5);
    const uint16_t *s = gp(src); if (n < 0) n = (int32_t)w_len(s) + 1;
    if (!dn) return (uint32_t)n;
    if (dn < n) { LAST_ERROR = 122; return 0; }
    for (int32_t i = 0; i < n; i++) {
        wint_t ch = s[i];
        if (flags & 0x100) ch = towlower(ch); else if (flags & 0x200) ch = towupper(ch);
        wr16(dst + 2 * (uint32_t)i, (uint16_t)ch);
    }
    return (uint32_t)n;
}
SHIM(kernel32_CompareStringW, 6) {
    uint32_t flags = ARG(1); int32_t n1 = (int32_t)ARG(3), n2 = (int32_t)ARG(5);
    const uint16_t *a = gp(ARG(2)), *b = gp(ARG(4));
    if (n1 < 0) n1 = (int32_t)w_len(a);
    if (n2 < 0) n2 = (int32_t)w_len(b);
    for (int32_t i = 0; i < n1 && i < n2; i++) {
        wint_t x = a[i], y = b[i];
        if (flags & 1) { x = towlower(x); y = towlower(y); }
        if (x != y) return x < y ? 1 : 3;
    }
    return n1 == n2 ? 2 : n1 < n2 ? 1 : 3;
}
SHIM(kernel32_VerLanguageNameW, 3) { return put_w(ARG(1), ARG(2), "English (United States)"); }
SHIM(kernel32_GetTimeZoneInformation, 1) {
    uint32_t z = ARG(0); memset(G2H(z), 0, 172);
    time_t t = time(NULL); struct tm lt; localtime_r(&t, &lt);
    wr32(z, (uint32_t)(int32_t)(-lt.tm_gmtoff / 60 + (lt.tm_isdst ? 60 : 0)));
    put_w(z + 4, 32, lt.tm_zone ? lt.tm_zone : "UTC");
    put_w(z + 88, 32, lt.tm_zone ? lt.tm_zone : "UTC");
    return 0;   // TIME_ZONE_ID_UNKNOWN: no daylight rules given
}
SHIM(kernel32_SystemTimeToFileTime, 2) {
    uint32_t st = ARG(0); struct tm g = {0};
    g.tm_year = rd16(st) - 1900; g.tm_mon = rd16(st + 2) - 1; g.tm_mday = rd16(st + 6);
    g.tm_hour = rd16(st + 8); g.tm_min = rd16(st + 10); g.tm_sec = rd16(st + 12);
    time_t t = timegm(&g);
    wr64(ARG(1), ((uint64_t)t + 11644473600ull) * 10000000ull + (uint64_t)rd16(st + 14) * 10000ull);
    return 1;
}
SHIM(kernel32_LocalFileTimeToFileTime, 2) {
    uint64_t v = rd64(ARG(0)); time_t t = (time_t)(v / 10000000ull - 11644473600ull);
    struct tm lt; localtime_r(&t, &lt);
    wr64(ARG(1), v - (uint64_t)((int64_t)lt.tm_gmtoff * 10000000ll));
    return 1;
}
SHIM(kernel32_GetSystemTime, 1) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); struct tm g; gmtime_r(&ts.tv_sec, &g);
    uint32_t st = ARG(0);
    wr16(st, (uint16_t)(g.tm_year + 1900)); wr16(st + 2, (uint16_t)(g.tm_mon + 1)); wr16(st + 4, (uint16_t)g.tm_wday);
    wr16(st + 6, (uint16_t)g.tm_mday); wr16(st + 8, (uint16_t)g.tm_hour); wr16(st + 10, (uint16_t)g.tm_min);
    wr16(st + 12, (uint16_t)g.tm_sec); wr16(st + 14, (uint16_t)(ts.tv_nsec / 1000000));
    return 0;
}
SHIM(kernel32_GetLocalTime, 1) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); struct tm g; localtime_r(&ts.tv_sec, &g);
    uint32_t st = ARG(0);
    wr16(st, (uint16_t)(g.tm_year + 1900)); wr16(st + 2, (uint16_t)(g.tm_mon + 1)); wr16(st + 4, (uint16_t)g.tm_wday);
    wr16(st + 6, (uint16_t)g.tm_mday); wr16(st + 8, (uint16_t)g.tm_hour); wr16(st + 10, (uint16_t)g.tm_min);
    wr16(st + 12, (uint16_t)g.tm_sec); wr16(st + 14, (uint16_t)(ts.tv_nsec / 1000000));
    return 0;
}

// ---------------- the console ----------------
// GetStdHandle's pseudo handles (-10, -11, -12) are kept: WriteFile and WriteConsole write them to stdout/stderr
SHIM(kernel32_GetStdHandle, 1) { uint32_t n = ARG(0); return (n == 0xFFFFFFF6u || n == 0xFFFFFFF5u || n == 0xFFFFFFF4u) ? n : 0xFFFFFFFFu; }
SHIM(kernel32_SetStdHandle, 2) { return 1; }
SHIM(kernel32_GetFileType, 1) {
    uint32_t h = ARG(0);
    if (h == 0xFFFFFFF6u || h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) return 2;   // FILE_TYPE_CHAR
    Handle *o = hget(h);
    if (o && o->type == H_FILE) return 1;   // FILE_TYPE_DISK
    LAST_ERROR = ERROR_INVALID_HANDLE; return 0;
}
SHIM(kernel32_GetConsoleMode, 2) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }   // not a console: callers use WriteFile
SHIM(kernel32_SetConsoleMode, 2) { return 0; }
SHIM(kernel32_FreeConsole, 0) { return 1; }
SHIM(kernel32_WriteConsoleW, 5) {
    uint32_t n = ARG(2); uint16_t *w = malloc(2 * ((size_t)n + 1)); memcpy(w, G2H(ARG(1)), 2 * (size_t)n); w[n] = 0;
    char *u = malloc(4 * (size_t)n + 4); w_to_utf8(w, u, 4 * (size_t)n + 4);
    write(ARG(0) == 0xFFFFFFF4u ? 2 : 1, u, strlen(u));
    free(w); free(u);
    if (ARG(3)) wr32(ARG(3), n);
    return 1;
}

// ---------------- synchronization: W names, Ex waits ----------------
static uint32_t named_open(int type, uint32_t wname) {
    char n[256]; wtou(wname, n, sizeof n);
    pthread_mutex_lock(&h_mu); Handle *o = hnamed(type, n); pthread_mutex_unlock(&h_mu);
    if (!o) { LAST_ERROR = ERROR_FILE_NOT_FOUND; return 0; }
    return HVAL(o - handles);
}
static uint32_t make_event(int manual, int initial, const char *name) {
    pthread_mutex_lock(&h_mu); Handle *ex = hnamed(H_EVENT, name); pthread_mutex_unlock(&h_mu);
    if (ex) { LAST_ERROR = ERROR_ALREADY_EXISTS; return HVAL(ex - handles); }
    uint32_t h = hnew(H_EVENT); Handle *o = hget(h);
    o->manual = manual; o->signaled = initial;
    if (name) snprintf(o->name, sizeof o->name, "%s", name);
    LAST_ERROR = 0;
    return h;
}
SHIM(kernel32_CreateEventW, 4) { char n[128]; wtou(ARG(3), n, sizeof n); return make_event(ARG(1) != 0, ARG(2) != 0, ARG(3) ? n : NULL); }
SHIM(kernel32_CreateMutexW, 3) {
    char n[128]; wtou(ARG(2), n, sizeof n);
    pthread_mutex_lock(&h_mu); Handle *ex = ARG(2) ? hnamed(H_MUTEX, n) : NULL; pthread_mutex_unlock(&h_mu);
    if (ex) { LAST_ERROR = ERROR_ALREADY_EXISTS; return HVAL(ex - handles); }
    uint32_t h = hnew(H_MUTEX); Handle *o = hget(h);
    if (ARG(1)) { o->owner = rt_thread()->tid; o->recursion = 1; }
    if (ARG(2)) snprintf(o->name, sizeof o->name, "%s", n);
    LAST_ERROR = 0;
    return h;
}
SHIM(kernel32_CreateSemaphoreW, 4) {
    char n[128]; wtou(ARG(3), n, sizeof n);
    pthread_mutex_lock(&h_mu); Handle *ex = ARG(3) ? hnamed(H_SEM, n) : NULL; pthread_mutex_unlock(&h_mu);
    if (ex) { LAST_ERROR = ERROR_ALREADY_EXISTS; return HVAL(ex - handles); }
    uint32_t h = hnew(H_SEM); Handle *o = hget(h);
    o->count = (int)ARG(1); o->max = (int)ARG(2);
    if (ARG(3)) snprintf(o->name, sizeof o->name, "%s", n);
    LAST_ERROR = 0;
    return h;
}
SHIM(kernel32_OpenEventW, 3) { return named_open(H_EVENT, ARG(2)); }
SHIM(kernel32_OpenMutexW, 3) { return named_open(H_MUTEX, ARG(2)); }
SHIM(kernel32_OpenSemaphoreW, 3) { return named_open(H_SEM, ARG(2)); }
SHIM(kernel32_WaitForSingleObjectEx, 3) { uint32_t h = ARG(0); return wait_many(1, &h, 0, ARG(1), ARG(2) != 0); }
SHIM(kernel32_WaitForMultipleObjectsEx, 5) {
    uint32_t n = ARG(0), hs[64];
    if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++) hs[i] = rd32(ARG(1) + 4 * i);
    return wait_many((int)n, hs, ARG(2) != 0, ARG(3), ARG(4) != 0);
}
SHIM(kernel32_SignalObjectAndWait, 4) {
    pthread_mutex_lock(&h_mu);
    Handle *o = hget(ARG(0));
    if (o) {
        if (o->type == H_EVENT) o->signaled = 1;
        else if (o->type == H_SEM && o->count < o->max) o->count++;
        else if (o->type == H_MUTEX && o->owner == rt_thread()->tid && !--o->recursion) o->owner = 0;
        kick_obj(o);
    }
    pthread_mutex_unlock(&h_mu);
    uint32_t h = ARG(1);
    return wait_many(1, &h, 0, ARG(2), ARG(3) != 0);
}
SHIM(kernel32_InitializeCriticalSectionAndSpinCount, 2) { cs_init_fields(ARG(0)); cs_get(ARG(0)); return 1; }
SHIM(kernel32_InitializeCriticalSectionEx, 3) { cs_init_fields(ARG(0)); cs_get(ARG(0)); return 1; }

// ---------------- threads ----------------
#define CURRENT_THREAD 0xFFFFFFFEu
SHIM(kernel32_GetCurrentThread, 0) { return CURRENT_THREAD; }
// a real handle for the calling thread (DuplicateHandle of GetCurrentThread()): one per thread, reused
static uint32_t self_handle(void) {
    RtThread *t = rt_thread();
    if (t->handle) return t->handle;
    uint32_t h = hnew(H_THREAD); Handle *o = hget(h); o->thread = t; t->handle = h;
    return h;
}
SHIM(kernel32_DuplicateHandle, 7) {
    uint32_t src = ARG(1), out = ARG(3), h;
    if (src == CURRENT_THREAD) h = self_handle();
    else if (src == 0xFFFFFFFFu) h = 0xFFFFFFFFu;
    else h = src;   // the same object (closing either closes it: callers here close one)
    if (out) wr32(out, h);
    return 1;
}
SHIM(kernel32_OpenThread, 3) {
    uint32_t tid = ARG(2);
    if (rt_thread()->tid == tid) return self_handle();
    pthread_mutex_lock(&h_mu);
    for (int i = 1; i < NHANDLES; i++) if (handles[i].type == H_THREAD && handles[i].thread && handles[i].thread->tid == tid) { pthread_mutex_unlock(&h_mu); return HVAL(i); }
    pthread_mutex_unlock(&h_mu);
    LAST_ERROR = 87; return 0;
}
SHIM(kernel32_ExitThread, 1) {
    RtThread *t = rt_thread();
    rt_thread_dll_notify(3);   // DLL_THREAD_DETACH
    pthread_mutex_lock(&h_mu);
    Handle *o = t->handle ? hget(t->handle) : NULL;
    if (o) { o->done = 1; o->exit_code = ARG(0); kick_obj(o); }
    pthread_mutex_unlock(&h_mu);
    if (rt_verbose) rt_log("[k32] ExitThread(%u) on thread %u", ARG(0), t->tid);
    pthread_exit(NULL);
}
SHIM(kernel32_QueueUserAPC, 3) {
    uint32_t h = ARG(1);
    if (h == CURRENT_THREAD || h == rt_thread()->handle) { apc_queue(ARG(0), ARG(2), 0, 0); return 1; }
    rt_log("[k32] QueueUserAPC to another thread (0x%x) is not supported", h);
    return 0;
}
SHIM(kernel32_SetThreadAffinityMask, 2) { return 0xFF; }
SHIM(kernel32_GetThreadPriority, 1) { return 0; }
SHIM(kernel32_SwitchToThread, 0) { sched_yield(); return 1; }

// ---------------- processes ----------------
#define CURRENT_PROCESS 0xFFFFFFFFu
SHIM(kernel32_OpenProcess, 3) { if (ARG(2) == 0x10) return CURRENT_PROCESS; LAST_ERROR = 87; return 0; }
SHIM(kernel32_GetExitCodeProcess, 2) { if (ARG(1)) wr32(ARG(1), 259); return 1; }   // STILL_ACTIVE
SHIM(kernel32_TerminateProcess, 2) {
    if (ARG(0) == CURRENT_PROCESS) { rt_log("[k32] TerminateProcess(self, %u)", ARG(1)); fflush(NULL); _exit((int)ARG(1)); }
    return 0;
}
SHIM(kernel32_GetPriorityClass, 1) { return 0x20; }   // NORMAL_PRIORITY_CLASS
SHIM(kernel32_SetPriorityClass, 2) { return 1; }
SHIM(kernel32_GetProcessTimes, 5) {
    struct rusage ru; getrusage(RUSAGE_SELF, &ru);
    uint64_t k = (uint64_t)ru.ru_stime.tv_sec * 10000000ull + (uint64_t)ru.ru_stime.tv_usec * 10ull;
    uint64_t u = (uint64_t)ru.ru_utime.tv_sec * 10000000ull + (uint64_t)ru.ru_utime.tv_usec * 10ull;
    if (ARG(1)) wr64(ARG(1), 0); if (ARG(2)) wr64(ARG(2), 0);
    if (ARG(3)) wr64(ARG(3), k); if (ARG(4)) wr64(ARG(4), u);
    return 1;
}
SHIM(kernel32_GetThreadTimes, 5) {
    if (ARG(1)) wr64(ARG(1), 0); if (ARG(2)) wr64(ARG(2), 0); if (ARG(3)) wr64(ARG(3), 0); if (ARG(4)) wr64(ARG(4), 0);
    return 1;
}
SHIM(kernel32_GetProcessWorkingSetSize, 3) { if (ARG(1)) wr32(ARG(1), 0x100000); if (ARG(2)) wr32(ARG(2), 0x40000000); return 1; }
SHIM(kernel32_SetProcessWorkingSetSize, 3) { return 1; }
SHIM(kernel32_CreateProcessW, 10) { LAST_ERROR = 2; return 0; }
SHIM(kernel32_CreatePipe, 4) { LAST_ERROR = 50; return 0; }   // ERROR_NOT_SUPPORTED
SHIM(kernel32_PeekNamedPipe, 6) { LAST_ERROR = 50; return 0; }

// ---------------- files (wide names) ----------------
static uint32_t open_file(const char *p, uint32_t acc, uint32_t disp, uint32_t flags) {
    int o = (acc & 0x40000000u) ? ((acc & 0x80000000u) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if ((acc & 0x10000000u)) o = O_RDWR;   // GENERIC_ALL
    switch (disp) {
    case 1: o |= O_CREAT | O_EXCL; break;
    case 2: o |= O_CREAT | O_TRUNC; break;
    case 4: o |= O_CREAT; break;
    case 5: o |= O_TRUNC; break;
    default: break;
    }
    struct stat st;
    if (!stat(p, &st) && S_ISDIR(st.st_mode)) {   // a directory handle (FILE_FLAG_BACKUP_SEMANTICS)
        int fd = open(p, O_RDONLY);
        if (fd < 0) { LAST_ERROR = file_error(); return INVALID_HANDLE; }
        uint32_t h = hnew(H_FILE); hget(h)->fd = fd; return h;
    }
    int existed = access(p, F_OK) == 0;
    int fd = open(p, o, 0644);
    if (trace_files < 0) trace_files = getenv("RT_TRACE_FILES") != NULL;
    if (fd < 0) { if (trace_files) rt_log("[file] CreateFileW %s -> %s", p, strerror(errno)); LAST_ERROR = file_error(); return INVALID_HANDLE; }
    uint32_t h = hnew(H_FILE); Handle *hd = hget(h);
    hd->fd = fd; hd->overlapped = (flags & 0x40000000u) != 0;
    if (trace_files) rt_log("[file] CreateFileW %s -> 0x%x", p, h);
    LAST_ERROR = (existed && (disp == 2 || disp == 4)) ? ERROR_ALREADY_EXISTS : 0;
    return h;
}
SHIM(kernel32_CreateFileW, 7) { char p[1024]; wpath(ARG(0), p, sizeof p); return open_file(p, ARG(1), ARG(4), ARG(5)); }
SHIM(kernel32_GetFileAttributesW, 1) {
    char p[1024]; struct stat st; wpath(ARG(0), p, sizeof p);
    if (stat(p, &st)) { LAST_ERROR = file_error(); return 0xFFFFFFFFu; }
    return attrs_of(&st);
}
// WIN32_FILE_ATTRIBUTE_DATA: attributes, creation / access / write FILETIMEs, size high, size low
static void attr_data(struct stat *st, uint32_t d) {
    wr32(d, attrs_of(st));
    unix_to_filetime(st->st_birthtime, d + 4); unix_to_filetime(st->st_atime, d + 12); unix_to_filetime(st->st_mtime, d + 20);
    wr32(d + 28, (uint32_t)((uint64_t)st->st_size >> 32)); wr32(d + 32, (uint32_t)st->st_size);
}
SHIM(kernel32_GetFileAttributesExW, 3) {
    char p[1024]; struct stat st; wpath(ARG(0), p, sizeof p);
    if (stat(p, &st)) { LAST_ERROR = file_error(); return 0; }
    attr_data(&st, ARG(2)); return 1;
}
SHIM(kernel32_GetFileAttributesExA, 3) {
    char p[1024]; struct stat st; rt_host_path(STR(0), p, sizeof p);
    if (stat(p, &st)) { LAST_ERROR = file_error(); return 0; }
    attr_data(&st, ARG(2)); return 1;
}
SHIM(kernel32_GetFileInformationByHandle, 2) {
    Handle *f = hget(ARG(0)); struct stat st;
    if (!f || f->type != H_FILE || fstat(f->fd, &st)) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    uint32_t d = ARG(1);
    attr_data(&st, d);                      // attributes and times at the same offsets
    wr32(d + 28, (uint32_t)st.st_dev);      // volume serial
    wr32(d + 32, (uint32_t)((uint64_t)st.st_size >> 32)); wr32(d + 36, (uint32_t)st.st_size);
    wr32(d + 40, (uint32_t)st.st_nlink);
    wr32(d + 44, (uint32_t)((uint64_t)st.st_ino >> 32)); wr32(d + 48, (uint32_t)st.st_ino);
    return 1;
}
SHIM(kernel32_SetFileAttributesW, 2) { return 1; }
SHIM(kernel32_SetFileTime, 4) { return 1; }
SHIM(kernel32_FlushFileBuffers, 1) { Handle *f = hget(ARG(0)); if (f && f->type == H_FILE) fsync(f->fd); return 1; }
SHIM(kernel32_LockFile, 5) { return 1; }
SHIM(kernel32_UnlockFile, 5) { return 1; }
SHIM(kernel32_DeleteFileW, 1) { char p[1024]; wpath(ARG(0), p, sizeof p); if (unlink(p)) { LAST_ERROR = file_error(); return 0; } return 1; }
SHIM(kernel32_CreateDirectoryW, 2) {
    char p[1024]; wpath(ARG(0), p, sizeof p);
    if (mkdir(p, 0755)) { LAST_ERROR = errno == EEXIST ? ERROR_ALREADY_EXISTS : file_error(); return 0; }
    return 1;
}
SHIM(kernel32_RemoveDirectoryW, 1) { char p[1024]; wpath(ARG(0), p, sizeof p); if (rmdir(p)) { LAST_ERROR = file_error(); return 0; } return 1; }
SHIM(kernel32_MoveFileW, 2) {
    char a[1024], b[1024]; wpath(ARG(0), a, sizeof a); wpath(ARG(1), b, sizeof b);
    if (rename(a, b)) { LAST_ERROR = file_error(); return 0; }
    return 1;
}
SHIM(kernel32_MoveFileExW, 3) {
    char a[1024], b[1024]; wpath(ARG(0), a, sizeof a); wpath(ARG(1), b, sizeof b);
    if (rename(a, b)) { LAST_ERROR = file_error(); return 0; }
    return 1;
}
SHIM(kernel32_ReplaceFileW, 6) {
    char a[1024], b[1024]; wpath(ARG(0), a, sizeof a); wpath(ARG(1), b, sizeof b);
    if (rename(b, a)) { LAST_ERROR = file_error(); return 0; }
    return 1;
}
SHIM(kernel32_CopyFileW, 3) {
    char a[1024], b[1024]; wpath(ARG(0), a, sizeof a); wpath(ARG(1), b, sizeof b);
    if (ARG(2) && access(b, F_OK) == 0) { LAST_ERROR = 80; return 0; }
    int in = open(a, O_RDONLY); if (in < 0) { LAST_ERROR = file_error(); return 0; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (out < 0) { close(in); LAST_ERROR = file_error(); return 0; }
    char buf[65536]; ssize_t r;
    while ((r = read(in, buf, sizeof buf)) > 0) write(out, buf, (size_t)r);
    close(in); close(out);
    return 1;
}
// WIN32_FIND_DATAW: attributes, 3 FILETIMEs, size high/low, 2 reserved, cFileName[260] at 44, cAlternateFileName[14]
static int find_next_w(Handle *f, uint32_t fd) {
    struct dirent *e;
    while ((e = readdir(f->dir))) {
        if (fnmatch(f->pattern, e->d_name, FNM_CASEFOLD)) continue;
        char full[1400]; struct stat st;
        snprintf(full, sizeof full, "%s/%s", f->dirpath, e->d_name);
        if (stat(full, &st)) continue;
        memset(G2H(fd), 0, 592);
        attr_data(&st, fd);
        put_w(fd + 44, 260, e->d_name);
        return 1;
    }
    return 0;
}
static uint32_t find_first(const char *p, uint32_t fd, int wide) {
    char pp[1024]; snprintf(pp, sizeof pp, "%s", p);
    char *slash = strrchr(pp, '/');
    uint32_t h = hnew(H_FIND); Handle *f = hget(h);
    if (slash) { *slash = 0; snprintf(f->dirpath, sizeof f->dirpath, "%s", *pp ? pp : "/"); snprintf(f->pattern, sizeof f->pattern, "%s", slash + 1); }
    else { snprintf(f->dirpath, sizeof f->dirpath, "."); snprintf(f->pattern, sizeof f->pattern, "%s", pp); }
    if (!strcmp(f->pattern, "*.*")) strcpy(f->pattern, "*");
    f->dir = opendir(f->dirpath);
    if (!f->dir || !(wide ? find_next_w(f, fd) : find_next(f, fd))) {
        f->type = H_FREE; if (f->dir) closedir(f->dir); f->dir = NULL; LAST_ERROR = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE;
    }
    f->overlapped = wide;   // (reused) the data layout FindNextFile fills
    return h;
}
SHIM(kernel32_FindFirstFileW, 2) { char p[1024]; wpath(ARG(0), p, sizeof p); return find_first(p, ARG(1), 1); }
SHIM(kernel32_FindFirstFileExW, 6) { char p[1024]; wpath(ARG(0), p, sizeof p); return find_first(p, ARG(2), 1); }
SHIM(kernel32_FindFirstFileExA, 6) { char p[1024]; rt_host_path(STR(0), p, sizeof p); return find_first(p, ARG(2), 0); }
SHIM(kernel32_FindNextFileW, 2) {
    Handle *f = hget(ARG(0));
    if (!f || f->type != H_FIND) return 0;
    if (!find_next_w(f, ARG(1))) { LAST_ERROR = ERROR_NO_MORE_FILES; return 0; }
    return 1;
}
SHIM(kernel32_GetCurrentDirectoryW, 2) {
    if (!cwd_win[0]) snprintf(cwd_win, sizeof cwd_win, "%s", rt_game.win_dir);
    return put_w(ARG(1), ARG(0), cwd_win);
}
SHIM(kernel32_SetCurrentDirectoryW, 1) { wtou(ARG(0), cwd_win, sizeof cwd_win); return 1; }
// GetFullPathName: relative names are taken from the current directory; "." and ".." are resolved
static void full_path(const char *in, char *out, size_t n) {
    char tmp[1024];
    if (!cwd_win[0]) snprintf(cwd_win, sizeof cwd_win, "%s", rt_game.win_dir);
    if ((in[0] && in[1] == ':') || (in[0] == '\\' && in[1] == '\\')) snprintf(tmp, sizeof tmp, "%s", in);
    else if (in[0] == '\\' || in[0] == '/') snprintf(tmp, sizeof tmp, "%.2s%s", cwd_win, in);
    else snprintf(tmp, sizeof tmp, "%s\\%s", cwd_win, in);
    for (char *p = tmp; *p; p++) if (*p == '/') *p = '\\';
    // resolve the components
    char *parts[128]; int np = 0; char *save = NULL;
    char prefix[8] = "";
    char *s = tmp;
    if (s[0] && s[1] == ':') { snprintf(prefix, sizeof prefix, "%.2s", s); s += 2; }
    for (char *t = strtok_r(s, "\\", &save); t && np < 128; t = strtok_r(NULL, "\\", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (np) np--; continue; }
        parts[np++] = t;
    }
    size_t o = (size_t)snprintf(out, n, "%s", prefix);
    for (int i = 0; i < np && o < n; i++) o += (size_t)snprintf(out + o, n - o, "\\%s", parts[i]);
    if (!np && o < n) snprintf(out + o, n - o, "\\");
}
SHIM(kernel32_GetFullPathNameW, 4) {
    char in[1024], out[1024]; wtou(ARG(0), in, sizeof in); full_path(in, out, sizeof out);
    uint32_t r = put_w(ARG(2), ARG(1), out);
    if (ARG(3) && r < ARG(1)) { char *b = strrchr(out, '\\'); wr32(ARG(3), b ? ARG(2) + 2 * (uint32_t)(b + 1 - out) : 0); }
    return r;
}
SHIM(kernel32_GetFullPathNameA, 4) {
    char out[1024]; full_path(STR(0), out, sizeof out);
    uint32_t r = put_a(ARG(2), ARG(1), out);
    if (ARG(3) && r < ARG(1)) { char *b = strrchr(out, '\\'); wr32(ARG(3), b ? ARG(2) + (uint32_t)(b + 1 - out) : 0); }
    return r;
}
SHIM(kernel32_GetTempPathW, 2) {
    char host[1100]; snprintf(host, sizeof host, "%s/Temp", rt_data_dir); mkdir(rt_data_dir, 0755); mkdir(host, 0755);
    char win[300]; snprintf(win, sizeof win, "%s\\Temp\\", rt_game.docs_dir);
    return put_w(ARG(1), ARG(0), win);
}
SHIM(kernel32_GetTempPathA, 2) {
    char host[1100]; snprintf(host, sizeof host, "%s/Temp", rt_data_dir); mkdir(rt_data_dir, 0755); mkdir(host, 0755);
    char win[300]; snprintf(win, sizeof win, "%s\\Temp\\", rt_game.docs_dir);
    return put_a(ARG(1), ARG(0), win);
}

// ---------------- file mappings (read into guest memory; writes are not carried back) ----------------
SHIM(kernel32_CreateFileMappingW, 6) {
    Handle *f = hget(ARG(0));
    uint32_t h = hnew(H_MAPPING); Handle *m = hget(h);
    m->fd = (f && f->type == H_FILE) ? dup(f->fd) : -1;
    m->count = (int)ARG(5);   // size low (pagefile-backed mappings)
    m->max = (int)ARG(2);     // protection
    return h;
}
SHIM(kernel32_CreateFileMappingA, 6) {
    Handle *f = hget(ARG(0));
    uint32_t h = hnew(H_MAPPING); Handle *m = hget(h);
    m->fd = (f && f->type == H_FILE) ? dup(f->fd) : -1;
    m->count = (int)ARG(5); m->max = (int)ARG(2);
    return h;
}
SHIM(kernel32_MapViewOfFile, 5) {
    Handle *m = hget(ARG(0));
    if (!m || m->type != H_MAPPING) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    uint64_t off = ((uint64_t)ARG(2) << 32) | ARG(3);
    uint32_t n = ARG(4);
    if (!n) {
        if (m->fd >= 0) { struct stat st; fstat(m->fd, &st); n = (uint32_t)(st.st_size - (off_t)off); }
        else n = (uint32_t)m->count;
    }
    uint32_t a = gvm_alloc(0, n ? n : 1, 1, 4);
    if (!a) { LAST_ERROR = 8; return 0; }
    if (m->fd >= 0 && n) pread(m->fd, G2H(a), n, (off_t)off);
    return a;
}
SHIM(kernel32_MapViewOfFileEx, 6) {
    Handle *m = hget(ARG(0));
    if (!m || m->type != H_MAPPING) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    uint64_t off = ((uint64_t)ARG(2) << 32) | ARG(3);
    uint32_t n = ARG(4);
    if (!n && m->fd >= 0) { struct stat st; fstat(m->fd, &st); n = (uint32_t)(st.st_size - (off_t)off); }
    uint32_t a = gvm_alloc(ARG(5), n ? n : 1, 1, 4);
    if (!a) { LAST_ERROR = 8; return 0; }
    if (m->fd >= 0 && n) pread(m->fd, G2H(a), n, (off_t)off);
    return a;
}
SHIM(kernel32_UnmapViewOfFile, 1) { return gvm_free(ARG(0)); }
SHIM(kernel32_FlushViewOfFile, 2) { return 1; }

// ---------------- SuspendThread / GetThreadContext (a conservative GC stopping the world) ----------------
// The target thread is stopped by a signal. Its guest registers may live in host registers and in its translated
// functions' host frames (they are only stored to the CPU at calls), so its handler copies the host registers and
// the used host stack into the guest stack below the guest esp, and GetThreadContext reports that lower esp: a
// collector scanning the guest stack from there sees every value the thread holds (a host word's low 32 bits are
// the guest value or guest address). Values the copy holds that are not pointers only keep objects alive longer.
#include <signal.h>
#include <sys/ucontext.h>
#define SUSPEND_SIG SIGUSR2
static void suspend_handler(int sig, siginfo_t *si, void *ucv) {
    (void)sig; (void)si;
    RtThread *t = rt_thread();
    if (!t || !t->suspend_count) return;
    ucontext_t *uc = ucv;
    CPU *c = t->cpu;
    uint64_t sp = uc->uc_mcontext->__ss.__sp;
    uint8_t *top = pthread_get_stackaddr_np(pthread_self());
    // destination: below the guest esp (keeping 256 bytes), down to the stack limit
    uint32_t gend = (c->esp - 256) & ~15u, glo = c->stack_lo + 4096;
    uint32_t room = gend > glo ? gend - glo : 0;
    uint64_t used = (uint64_t)(top - (uint8_t *)(uintptr_t)sp);
    uint32_t regs = (uint32_t)sizeof uc->uc_mcontext->__ss.__x + 32;
    if (used + regs > room) used = room > regs ? room - regs : 0;
    uint32_t dst = (gend - (uint32_t)used - regs) & ~15u;
    memcpy(G2H(dst), uc->uc_mcontext->__ss.__x, sizeof uc->uc_mcontext->__ss.__x);
    uint64_t extra[4] = {uc->uc_mcontext->__ss.__fp, uc->uc_mcontext->__ss.__lr, sp, 0};
    memcpy(G2H(dst + sizeof uc->uc_mcontext->__ss.__x), extra, sizeof extra);
    if (used) memcpy(G2H(dst + regs), (void *)(uintptr_t)sp, (size_t)used);
    t->suspend_esp = dst;
    __atomic_store_n(&t->suspended, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&t->suspend_count, __ATOMIC_SEQ_CST)) { struct timespec ts = {0, 100000}; nanosleep(&ts, NULL); }
    __atomic_store_n(&t->suspended, 0, __ATOMIC_SEQ_CST);
}
static void suspend_init(void) {
    static int done;
    if (done) return;
    done = 1;
    struct sigaction sa = {0};
    sa.sa_sigaction = suspend_handler; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SUSPEND_SIG, &sa, NULL);
}
static RtThread *thread_of(uint32_t h) {
    if (h == CURRENT_THREAD) return rt_thread();
    Handle *o = hget(h);
    return o && o->type == H_THREAD ? o->thread : NULL;
}
SHIM(kernel32_SuspendThread, 1) {
    RtThread *t = thread_of(ARG(0));
    if (!t || t == rt_thread() || !t->pt) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0xFFFFFFFFu; }
    suspend_init();
    uint32_t prev = (uint32_t)__atomic_fetch_add(&t->suspend_count, 1, __ATOMIC_SEQ_CST);
    if (!prev) {
        pthread_kill(t->pt, SUSPEND_SIG);
        while (!__atomic_load_n(&t->suspended, __ATOMIC_SEQ_CST)) sched_yield();
    }
    return prev;
}
uint32_t rt_resume_suspended(RtThread *t) {
    uint32_t prev = (uint32_t)__atomic_fetch_sub(&t->suspend_count, 1, __ATOMIC_SEQ_CST);
    if (prev == 1) while (__atomic_load_n(&t->suspended, __ATOMIC_SEQ_CST)) sched_yield();
    return prev;
}
// CONTEXT (x86): ContextFlags 0, Edi 156, Esi 160, Ebx 164, Edx 168, Ecx 172, Eax 176, Ebp 180, Eip 184, EFlags 192, Esp 196
SHIM(kernel32_GetThreadContext, 2) {
    RtThread *t = thread_of(ARG(0));
    if (!t) { LAST_ERROR = ERROR_INVALID_HANDLE; return 0; }
    CPU *x = t->cpu; uint32_t ctx = ARG(1);
    wr32(ctx + 156, x->edi); wr32(ctx + 160, x->esi); wr32(ctx + 164, x->ebx); wr32(ctx + 168, x->edx);
    wr32(ctx + 172, x->ecx); wr32(ctx + 176, x->eax); wr32(ctx + 180, x->ebp); wr32(ctx + 184, x->fn);
    wr32(ctx + 188, 0x1B); wr32(ctx + 192, 0x202); wr32(ctx + 200, 0x23);
    wr32(ctx + 196, t == rt_thread() || !t->suspended ? x->esp : t->suspend_esp);
    if (getenv("RT_VQUERY_TRACE")) rt_log("[k32] GetThreadContext(tid %u): esp 0x%x (guest esp 0x%x, stack 0x%x-0x%x)", t->tid, rd32(ctx + 196), x->esp, x->stack_lo, x->stack_hi);
    return 1;
}
SHIM(kernel32_SetThreadContext, 2) { rt_log("[k32] SetThreadContext(0x%x): not supported", ARG(0)); LAST_ERROR = 50; return 0; }

// MsgWaitForMultipleObjects(n, handles, all, ms, wake mask): no window messages wake it here
SHIM(user32_MsgWaitForMultipleObjects, 5) {
    uint32_t n = ARG(0), hs[64], ms = ARG(3);
    if (!n) { if (ms && ms != 0xFFFFFFFFu) usleep(ms * 1000u); else if (!ms) sched_yield(); return WAIT_TIMEOUT; }
    if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++) hs[i] = rd32(ARG(1) + 4 * i);
    return wait_many((int)n, hs, ARG(2) != 0, ms, 0);
}
