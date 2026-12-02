// Modules: the exe and the DLLs translated beside it (rt32.c loads them), and Windows' own DLLs, which have no image
// here: they get pseudo handles, and GetProcAddress on them finds the runtime's shims by name.
#include "rt32.h"
#include <strings.h>
#include <dlfcn.h>

uint32_t rt_load_module(const char *name);
uint32_t rt_module_export(uint32_t base, uint32_t name_or_ord);
const char *rt_module_file(uint32_t handle);

// Windows DLLs: a handle each, in a range nothing is mapped at (0xFE000000 + 64 KiB * index)
#define OSDLL_BASE 0xFE000000u
static char osdlls[64][32]; static int nosdll;
static pthread_mutex_t os_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *const known[] = {"kernel32", "kernelbase", "ntdll", "user32", "gdi32", "advapi32", "shell32", "ole32",
    "oleaut32", "ws2_32", "mswsock", "winmm", "version", "psapi", "shlwapi", "imm32", "hid", "setupapi", "dnsapi",
    "iphlpapi", "winhttp", "msacm32", "opengl32", "dbghelp", "msvcrt", "xinput1_3", "xinput9_1_0", "d3d9", "d3d11",
    "dxgi", "dsound", "dinput8", "xaudio2_7", "comctl32", "secur32", "crypt32", "rpcrt4", "uxtheme", "dwmapi", 0};
static void stem(const char *in, char *out, size_t n) {
    const char *b = in;
    for (const char *p = in; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    snprintf(out, n, "%s", b);
    size_t l = strlen(out);
    if (l > 4 && !strcasecmp(out + l - 4, ".dll")) out[l - 4] = 0;
    for (char *p = out; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;
}
static uint32_t os_handle(const char *name, int create) {
    char s[64]; stem(name, s, sizeof s);
    pthread_mutex_lock(&os_mu);
    for (int i = 0; i < nosdll; i++) if (!strcmp(osdlls[i], s)) { pthread_mutex_unlock(&os_mu); return OSDLL_BASE + 0x10000u * (uint32_t)i; }
    int ok = 0;
    for (int k = 0; known[k]; k++) if (!strcmp(known[k], s)) ok = 1;
    if (!ok && !strncmp(s, "api-ms-win-", 11)) ok = 1;
    uint32_t h = 0;
    if ((ok || create) && nosdll < 64) { snprintf(osdlls[nosdll], 32, "%s", s); h = OSDLL_BASE + 0x10000u * (uint32_t)nosdll++; }
    pthread_mutex_unlock(&os_mu);
    return h;
}
static const char *os_name(uint32_t h) {
    if (h < OSDLL_BASE || h >= OSDLL_BASE + 0x10000u * 64 || (h & 0xFFFF)) return NULL;
    uint32_t i = (h - OSDLL_BASE) >> 16;
    return i < (uint32_t)nosdll ? osdlls[i] : NULL;
}

static uint32_t load(const char *name) {
    uint32_t h = rt_load_module(name);
    if (h) return h;
    h = os_handle(name, 0);
    if (!h) { rt_log("[rt] LoadLibrary(%s): no such module", name); LAST_ERROR = 126; }
    return h;
}
static uint32_t handle_of(const char *name) {   // GetModuleHandle: loaded modules only
    if (!name) return gimage_base;
    if (!strcasecmp(name, rt_game.exe)) return gimage_base;
    // a translated module that is already loaded
    extern uint32_t rt_module_loaded(const char *name);
    uint32_t h = rt_module_loaded(name);
    if (h) return h;
    h = os_handle(name, 0);
    if (!h) LAST_ERROR = 126;
    return h;
}

SHIM(kernel32_LoadLibraryA, 1) { return load(STR(0)); }
SHIM(kernel32_LoadLibraryW, 1) { char n[520]; w_to_utf8(WSTR(0), n, sizeof n); return load(n); }
SHIM(kernel32_LoadLibraryExA, 3) { return load(STR(0)); }
SHIM(kernel32_LoadLibraryExW, 3) { char n[520]; w_to_utf8(WSTR(0), n, sizeof n); return load(n); }
SHIM(kernel32_FreeLibrary, 1) { return 1; }   // modules stay loaded
SHIM(kernel32_DisableThreadLibraryCalls, 1) { rt_module_no_thread_calls(ARG(0)); return 1; }
SHIM(kernel32_GetModuleHandleA, 1) { return handle_of(ARG(0) ? STR(0) : NULL); }
SHIM(kernel32_GetModuleHandleW, 1) { char n[520]; if (!ARG(0)) return gimage_base; w_to_utf8(WSTR(0), n, sizeof n); return handle_of(n); }
// GetModuleHandleEx: flags 4 (FROM_ADDRESS) finds the module that holds an address
SHIM(kernel32_GetModuleHandleExW, 3) {
    uint32_t flags = ARG(0), out = ARG(2), h;
    if (flags & 4) { extern uint32_t rt_module_of(uint32_t a); h = rt_module_of(ARG(1)); }
    else if (!ARG(1)) h = gimage_base;
    else { char n[520]; w_to_utf8(WSTR(1), n, sizeof n); h = handle_of(n); }
    if (out) wr32(out, h);
    if (!h) LAST_ERROR = 126;
    return h != 0;
}
SHIM(kernel32_GetModuleHandleExA, 3) {
    uint32_t flags = ARG(0), out = ARG(2), h;
    if (flags & 4) { extern uint32_t rt_module_of(uint32_t a); h = rt_module_of(ARG(1)); }
    else h = handle_of(ARG(1) ? STR(1) : NULL);
    if (out) wr32(out, h);
    if (!h) LAST_ERROR = 126;
    return h != 0;
}

SHIM(kernel32_GetProcAddress, 2) {
    uint32_t h = ARG(0), name = ARG(1);
    if (rt_module_file(h)) {
        uint32_t a = rt_module_export(h, name);
        if (!a && h == gimage_base && name >= 0x10000) {
            // the exe's namespace (Mono's "__Internal" P/Invoke library in full-AOT mode): the Windows API shims
            const char *n = G2H(name);
            for (int k = 0; known[k] && !a; k++) {
                char sym[300]; snprintf(sym, sizeof sym, "I_%s_%s", known[k], n);
                gfn f = (gfn)dlsym(RTLD_DEFAULT, sym);
                if (f) { char *label = malloc(strlen(sym) + 1); strcpy(label, sym + 2); a = rt_host_fn(f, label); }
            }
            if (a) return a;
        }
        if (!a) { LAST_ERROR = 127; if (rt_verbose && name >= 0x10000) rt_log("[rt] GetProcAddress(%s, %s): not exported", rt_module_file(h), (const char *)G2H(name)); }
        return a;
    }
    const char *dll = os_name(h);
    if (name < 0x10000) { rt_log("[rt] GetProcAddress(%s, #%u): ordinals of Windows DLLs are not supported", dll ? dll : "?", name); LAST_ERROR = 127; return 0; }
    const char *n = G2H(name);
    gfn f = rt_import_by_name(dll, n);
    if (!f && dll) {   // a shim no image imports (P/Invoke, late binding): by its symbol, I_<dll>_<name>
        char sym[300]; snprintf(sym, sizeof sym, "I_%s_%s", dll, n);
        for (char *p = sym + 2; *p && *p != '_'; p++) if (*p == '-' || *p == '.') *p = '_';
        f = (gfn)dlsym(RTLD_DEFAULT, sym);
    }
    if (!f) {
        if (rt_verbose || getenv("RT_GPA_TRACE")) rt_log("[rt] GetProcAddress(%s, %s): not implemented", dll ? dll : "?", n);
        LAST_ERROR = 127; return 0;
    }
    char *label = malloc(strlen(n) + (dll ? strlen(dll) : 1) + 2); sprintf(label, "%s!%s", dll ? dll : "?", n);
    return rt_host_fn(f, label);
}

// the module's path as the game sees it: the exe and its DLLs are in the game's folder
static void module_path(uint32_t h, char *out, size_t n) {
    const char *f = (!h || h == gimage_base) ? rt_game.exe : rt_module_file(h);
    if (!f) { const char *o = os_name(h); snprintf(out, n, "C:\\windows\\system32\\%s.dll", o ? o : "unknown"); return; }
    const char *b = f; for (const char *p = f; *p; p++) if (*p == '/') b = p + 1;
    // DLLs sit beside the exe (rt_game.exe may name a subfolder, e.g. "bin\\game.exe")
    const char *exe = rt_game.exe, *sep = strrchr(exe, '\\');
    if (f != rt_game.exe && sep) snprintf(out, n, "%s\\%.*s\\%s", rt_game.win_dir, (int)(sep - exe), exe, b);
    else snprintf(out, n, "%s\\%s", rt_game.win_dir, b);
}
SHIM(kernel32_GetModuleFileNameA, 3) {
    char p[600]; module_path(ARG(0), p, sizeof p);
    uint32_t n = ARG(2); size_t len = strlen(p);
    if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), p, len); wr8(ARG(1) + (uint32_t)len, 0);
    return (uint32_t)len;
}
SHIM(kernel32_GetModuleFileNameW, 3) {
    char p[600]; module_path(ARG(0), p, sizeof p);
    uint16_t w[600]; utf8_to_w(p, w, 600);
    uint32_t n = ARG(2); size_t len = w_len(w);
    if (!n) return 0;
    if (len >= n) { len = n - 1; LAST_ERROR = 122; }
    memcpy(G2H(ARG(1)), w, 2 * len); wr16(ARG(1) + 2 * (uint32_t)len, 0);
    return (uint32_t)len;
}
