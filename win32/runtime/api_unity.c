// The rest of what a Unity 5 player (32-bit) imports: windows, dialogs, displays and monitors, raw input, the
// clipboard, IME, GDI, OpenGL 1.1 (Unity links it whatever renderer it uses), waveOut/waveIn and ACM, HID, CryptoAPI
// hashes, event logs, DNS and the rest. Most answer "not available" the way Windows does without that device or
// service; the ones a player needs to start (displays, monitors, the command line, memory status) answer for real.
// Each stdcall shim pops exactly its arguments (a 32-bit guest's stack depends on it).
#include "rt32.h"
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <strings.h>

static uint32_t put_a(uint32_t buf, uint32_t n, const char *s) {
    uint32_t len = (uint32_t)strlen(s);
    if (len + 1 > n) return len + 1;
    memcpy(G2H(buf), s, len + 1);
    return len;
}
static uint32_t put_w(uint32_t buf, uint32_t n, const char *s) {
    uint16_t w[1024]; utf8_to_w(s, w, 1024);
    uint32_t len = (uint32_t)w_len(w);
    if (len + 1 > n) return len + 1;
    memcpy(G2H(buf), w, 2 * (len + 1));
    return len;
}
#define STUB(sym, n, r) SHIM(sym, n) { return (r); }

// ---------------- kernel32 ----------------
STUB(kernel32_CancelIo, 1, 1)
STUB(kernel32_FlushConsoleInputBuffer, 1, 1)
STUB(kernel32_FlushInstructionCache, 3, 1)
STUB(kernel32_ReadConsoleInputA, 4, 0)
STUB(kernel32_SetConsoleCtrlHandler, 2, 1)
STUB(kernel32_HeapQueryInformation, 5, 0)
STUB(kernel32_HeapSetInformation, 4, 1)
STUB(kernel32_VerifyVersionInfoW, 4, 1)   // (info, type mask, 64-bit condition mask): a modern Windows
SHIM(kernel32_TerminateThread, 2) { rt_log("[k32] TerminateThread(0x%x): ignored", ARG(0)); return 1; }
SHIM(kernel32_ExpandEnvironmentStringsA, 3) { return put_a(ARG(1), ARG(2), STR(0) ? STR(0) : "") + 1; }   // no %VAR% here
SHIM(kernel32_ExpandEnvironmentStringsW, 3) { char s[1024]; w_to_utf8(WSTR(0), s, sizeof s); return put_w(ARG(1), ARG(2), s) + 1; }
SHIM(kernel32_FileTimeToDosDateTime, 3) { if (ARG(1)) wr16(ARG(1), 0x5821); if (ARG(2)) wr16(ARG(2), 0); return 1; }
extern char rt_cmdline[1024];
SHIM(kernel32_GetCommandLineW, 0) {
    static uint32_t w;
    if (!w) { uint16_t buf[1024]; utf8_to_w(rt_cmdline, buf, 1024); size_t n = w_len(buf); w = gmalloc(2 * (uint32_t)(n + 1)); memcpy(G2H(w), buf, 2 * (n + 1)); }
    return w;
}
static void local_tm(uint32_t st, struct tm *t) {
    if (st) { memset(t, 0, sizeof *t); t->tm_year = rd16(st) - 1900; t->tm_mon = rd16(st + 2) - 1; t->tm_mday = rd16(st + 6);
              t->tm_hour = rd16(st + 8); t->tm_min = rd16(st + 10); t->tm_sec = rd16(st + 12); }
    else { time_t now = time(NULL); localtime_r(&now, t); }
}
SHIM(kernel32_GetDateFormatA, 6) { struct tm t; local_tm(ARG(2), &t); char s[32]; strftime(s, sizeof s, "%m/%d/%Y", &t); return ARG(5) ? put_a(ARG(4), ARG(5), s) + 1 : (uint32_t)strlen(s) + 1; }
SHIM(kernel32_GetTimeFormatA, 6) { struct tm t; local_tm(ARG(2), &t); char s[32]; strftime(s, sizeof s, "%H:%M:%S", &t); return ARG(5) ? put_a(ARG(4), ARG(5), s) + 1 : (uint32_t)strlen(s) + 1; }
SHIM(kernel32_GetProcessAffinityMask, 3) { if (ARG(1)) wr32(ARG(1), 0xFF); if (ARG(2)) wr32(ARG(2), 0xFF); return 1; }
static uint64_t phys_mem(void) { uint64_t m = 0; size_t n = sizeof m; sysctlbyname("hw.memsize", &m, &n, NULL, 0); return m; }
SHIM(kernel32_GlobalMemoryStatus, 1) {
    uint32_t m = ARG(0); uint64_t p = phys_mem(); uint32_t p32 = p > 0x7FFFFFFFull ? 0x7FFFFFFFu : (uint32_t)p;
    wr32(m, 32); wr32(m + 4, 30); wr32(m + 8, p32); wr32(m + 12, p32 / 2); wr32(m + 16, p32); wr32(m + 20, p32 / 2);
    wr32(m + 24, 0xFFFE0000u); wr32(m + 28, 0xC0000000u);
    return 0;
}
SHIM(kernel32_GlobalMemoryStatusEx, 1) {
    uint32_t m = ARG(0); uint64_t p = phys_mem();
    wr32(m + 4, 30); wr64(m + 8, p); wr64(m + 16, p / 2); wr64(m + 24, p); wr64(m + 32, p / 2);
    wr64(m + 40, 0xFFFE0000ull); wr64(m + 48, 0xC0000000ull); wr64(m + 56, 0);
    return 1;
}
SHIM(kernel32_SetFilePointerEx, 5) {   // (handle, LARGE_INTEGER distance: two slots, new position *, method)
    uint32_t h = ARG(0), lo = ARG(1), hi = ARG(2), out = ARG(3), how = ARG(4);
    // through SetFilePointer: its high word in and out
    uint32_t hiw = gmalloc(4); wr32(hiw, hi);
    uint32_t args[4] = {h, lo, hiw, how};
    extern void I_kernel32_SetFilePointer(CPU *c);
    uint32_t sp = c->esp;
    for (int i = 3; i >= 0; i--) { c->esp -= 4; wr32(c->esp, args[i]); }
    c->esp -= 4; wr32(c->esp, 0);
    I_kernel32_SetFilePointer(c);
    c->esp = sp;
    uint32_t r = c->eax;
    if (out) { wr32(out, r); wr32(out + 4, rd32(hiw)); }
    gfree(hiw);
    return r != 0xFFFFFFFFu || LAST_ERROR == 0;
}
// singly linked lists (SLIST_HEADER: next, depth, sequence), under one lock
static pthread_mutex_t slist_mu = PTHREAD_MUTEX_INITIALIZER;
SHIM(kernel32_InterlockedPushEntrySList, 2) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = ARG(1), old = rd32(h);
    wr32(e, old); wr32(h, e); wr16(h + 4, (uint16_t)(rd16(h + 4) + 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1));
    pthread_mutex_unlock(&slist_mu);
    return old;
}
SHIM(kernel32_InterlockedPopEntrySList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h);
    if (e) { wr32(h, rd32(e)); wr16(h + 4, (uint16_t)(rd16(h + 4) - 1)); wr16(h + 6, (uint16_t)(rd16(h + 6) + 1)); }
    pthread_mutex_unlock(&slist_mu);
    return e;
}
SHIM(kernel32_InterlockedFlushSList, 1) {
    pthread_mutex_lock(&slist_mu);
    uint32_t h = ARG(0), e = rd32(h); wr32(h, 0); wr16(h + 4, 0);
    pthread_mutex_unlock(&slist_mu);
    return e;
}
SHIM(kernel32_lstrlenA, 1) { return STR(0) ? (uint32_t)strlen(STR(0)) : 0; }
SHIM(kernel32_lstrcpyA, 2) { strcpy(G2H(ARG(0)), STR(1)); return ARG(0); }
SHIM(kernel32_lstrcpynA, 3) { uint32_t n = ARG(2); if (n) { strncpy(G2H(ARG(0)), STR(1), n - 1); wr8(ARG(0) + n - 1, 0); } return ARG(0); }
SHIM(kernel32_lstrcpynW, 3) {
    uint32_t n = ARG(2), d = ARG(0), s = ARG(1), i = 0;
    for (; i + 1 < n; i++) { uint16_t ch = rd16(s + 2 * i); if (!ch) break; wr16(d + 2 * i, ch); }
    if (n) wr16(d + 2 * i, 0);
    return d;
}
SHIM(kernel32_GetFileTime, 4) {
    // (handle, creation, access, write): the files' times are not needed by anything here; now for all three
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t v = ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull;
    for (int i = 1; i < 4; i++) if (ARG(i)) wr64(ARG(i), v);
    return 1;
}

// ---------------- ole32 / oleaut32 ----------------
SHIM(ole32_CoCreateGuid, 1) { arc4random_buf(G2H(ARG(0)), 16); wr8(ARG(0) + 7, (uint8_t)((rd8(ARG(0) + 7) & 0x0F) | 0x40)); return 0; }
SHIM(ole32_StringFromGUID2, 3) {
    uint32_t g = ARG(0); char s[64];
    snprintf(s, sizeof s, "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", rd32(g), rd16(g + 4), rd16(g + 6),
             rd8(g + 8), rd8(g + 9), rd8(g + 10), rd8(g + 11), rd8(g + 12), rd8(g + 13), rd8(g + 14), rd8(g + 15));
    if (ARG(2) < 39) return 0;
    put_w(ARG(1), ARG(2), s); return 39;
}
SHIM(oleaut32_ord8, 1) { memset(G2H(ARG(0)), 0, 16); return 0; }       // VariantInit
SHIM(oleaut32_ord9, 1) { wr16(ARG(0), 0); return 0; }                  // VariantClear
STUB(oleaut32_ord12, 4, 0x80004001u)                                   // VariantChangeType

// ---------------- winmm: no waveOut / waveIn devices ----------------
#define MMSYSERR_BADDEVICEID 2
STUB(winmm_waveOutGetNumDevs, 0, 0)
STUB(winmm_waveInGetNumDevs, 0, 0)
STUB(winmm_waveOutGetDevCapsA, 3, MMSYSERR_BADDEVICEID) STUB(winmm_waveOutGetDevCapsW, 3, MMSYSERR_BADDEVICEID)
STUB(winmm_waveInGetDevCapsA, 3, MMSYSERR_BADDEVICEID) STUB(winmm_waveInGetDevCapsW, 3, MMSYSERR_BADDEVICEID)
STUB(winmm_waveOutOpen, 6, MMSYSERR_BADDEVICEID) STUB(winmm_waveInOpen, 6, MMSYSERR_BADDEVICEID)
STUB(winmm_waveOutClose, 1, 5) STUB(winmm_waveInClose, 1, 5)   // MMSYSERR_INVALHANDLE
STUB(winmm_waveOutPrepareHeader, 3, 5) STUB(winmm_waveOutUnprepareHeader, 3, 5) STUB(winmm_waveOutWrite, 3, 5)
STUB(winmm_waveOutReset, 1, 5) STUB(winmm_waveOutGetPosition, 3, 5)
STUB(winmm_waveInPrepareHeader, 3, 5) STUB(winmm_waveInUnprepareHeader, 3, 5) STUB(winmm_waveInAddBuffer, 3, 5)
STUB(winmm_waveInStart, 1, 5) STUB(winmm_waveInReset, 1, 5)
// msacm32: no codecs
STUB(msacm32_acmFormatSuggest, 5, 1) STUB(msacm32_acmStreamConvert, 3, 1) STUB(msacm32_acmStreamOpen, 8, 1)
STUB(msacm32_acmStreamPrepareHeader, 3, 1) STUB(msacm32_acmStreamSize, 4, 1) STUB(msacm32_acmStreamUnprepareHeader, 3, 1)

// ---------------- network services ----------------
SHIM(winhttp_WinHttpGetIEProxyConfigForCurrentUser, 1) { memset(G2H(ARG(0)), 0, 16); return 1; }
STUB(iphlpapi_GetIpAddrTable, 3, 50)
STUB(dnsapi_DnsFree, 2, 0)
STUB(dnsapi_DnsQuery_A, 6, 9003)   // DNS_ERROR_RCODE_NAME_ERROR
STUB(ws2_32_WSAEnumNetworkEvents, 3, 0xFFFFFFFFu) STUB(ws2_32_WSAResetEvent, 1, 1) STUB(ws2_32_WSASetEvent, 1, 1)
SHIM(ws2_32_WSAWaitForMultipleEvents, 5) { if (ARG(3) && ARG(3) != 0xFFFFFFFFu) usleep(ARG(3) * 1000u); return 0x102; }
STUB(ws2_32_freeaddrinfo, 1, 0)
STUB(ws2_32_getaddrinfo, 4, 11001)   // WSAHOST_NOT_FOUND
STUB(ws2_32_getnameinfo, 7, 11001)
STUB(ws2_32_ord103, 5, 0)            // WSAAsyncGetHostByName
STUB(ws2_32_ord108, 1, 0xFFFFFFFFu)  // WSACancelAsyncRequest

// ---------------- imm32, shlwapi, shell32, version ----------------
STUB(imm32_ImmAssociateContext, 2, 0) STUB(imm32_ImmAssociateContextEx, 3, 1) STUB(imm32_ImmGetCompositionStringW, 4, 0)
STUB(imm32_ImmGetConversionStatus, 3, 0) STUB(imm32_ImmSetCompositionStringW, 6, 0) STUB(imm32_ImmSetOpenStatus, 2, 0)
SHIM(shlwapi_PathCanonicalizeW, 2) { char s[1024]; w_to_utf8(WSTR(1), s, sizeof s); put_w(ARG(0), 260, s); return 1; }
SHIM(shlwapi_PathFileExistsW, 1) { char u[1024], p[1024]; struct stat st; w_to_utf8(WSTR(0), u, sizeof u); return stat(rt_host_path(u, p, sizeof p), &st) == 0; }
STUB(shlwapi_SHDeleteKeyW, 2, 2)
// CommandLineToArgvW(cmdline, &argc): one block holding the pointer array and the strings, freed with LocalFree
// DLLVERSIONINFO {cbSize, major, minor, build, platform}: the shell of Windows 7 SP1 (6.1.7601, DLLVER_PLATFORM_NT)
SHIM(shell32_DllGetVersion, 1) {
    uint32_t v = ARG(0);
    if (!v || rd32(v) < 20) return 0x80070057u;   // E_INVALIDARG
    wr32(v + 4, 6); wr32(v + 8, 1); wr32(v + 12, 7601); wr32(v + 16, 2);
    return 0;
}
SHIM(shell32_CommandLineToArgvW, 2) {
    char line[2048]; w_to_utf8(WSTR(0), line, sizeof line);
    char *args[128]; int n = 0; char buf[2048]; size_t o = 0; const char *p = line;
    while (*p && n < 127) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        args[n++] = &buf[o]; int q = 0;
        while (*p && (q || (*p != ' ' && *p != '\t')) && o < sizeof buf - 2) { if (*p == '"') { q = !q; p++; continue; } buf[o++] = *p++; }
        buf[o++] = 0;
    }
    uint32_t size = 4 * (uint32_t)(n + 1);
    for (int i = 0; i < n; i++) size += 2 * (uint32_t)(strlen(args[i]) + 1);
    uint32_t blk = gcalloc(1, size), s = blk + 4 * (uint32_t)(n + 1);
    for (int i = 0; i < n; i++) { wr32(blk + 4 * (uint32_t)i, s); uint32_t len = put_w(s, 1024, args[i]); s += 2 * (len + 1); }
    if (ARG(1)) wr32(ARG(1), (uint32_t)n);
    return blk;
}
STUB(shell32_ShellExecuteW, 6, 2)   // ERROR_FILE_NOT_FOUND (<= 32: failed)
STUB(shell32_SHFileOperationW, 1, 1)
STUB(version_GetFileVersionInfoA, 4, 0) STUB(version_GetFileVersionInfoSizeA, 2, 0) STUB(version_VerQueryValueA, 4, 0)

// ---------------- advapi32 ----------------
STUB(advapi32_CryptCreateHash, 5, 0) STUB(advapi32_CryptDestroyHash, 1, 1) STUB(advapi32_CryptDestroyKey, 1, 1)
STUB(advapi32_CryptGetHashParam, 5, 0) STUB(advapi32_CryptHashData, 4, 0) STUB(advapi32_CryptImportKey, 6, 0)
STUB(advapi32_CryptVerifySignatureA, 6, 0)
STUB(advapi32_RegisterEventSourceA, 2, 0x9000) STUB(advapi32_DeregisterEventSource, 1, 1)
SHIM(advapi32_ReportEventA, 9) { return 1; }
SHIM(advapi32_GetUserNameA, 2) { uint32_t n = rd32(ARG(1)); uint32_t r = put_a(ARG(0), n, "Player"); wr32(ARG(1), r < n ? r + 1 : r); return r < n; }
// the registry: nothing is kept yet (reads find nothing, writes succeed)
SHIM(advapi32_RegCreateKeyExW, 9) { if (ARG(7)) wr32(ARG(7), 0x80001000u); if (ARG(8)) wr32(ARG(8), 1); return 0; }
SHIM(advapi32_RegCreateKeyW, 3) { if (ARG(2)) wr32(ARG(2), 0x80001000u); return 0; }
STUB(advapi32_RegSetValueExA, 6, 0) STUB(advapi32_RegSetValueExW, 6, 0) STUB(advapi32_RegDeleteValueA, 2, 2)

// ---------------- hid: no devices through it ----------------
#define HIDP_STATUS_INVALID_PREPARSED_DATA 0xC0110001u
STUB(hid_HidD_FreePreparsedData, 1, 1) STUB(hid_HidD_GetPreparsedData, 2, 0) STUB(hid_HidD_GetProductString, 3, 0)
SHIM(hid_HidD_GetHidGuid, 1) {   // {4D1E55B2-F16F-11CF-88CB-001111000030}
    static const uint8_t g[16] = {0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11, 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(G2H(ARG(0)), g, 16); return 0;
}
STUB(hid_HidP_GetButtonCaps, 4, HIDP_STATUS_INVALID_PREPARSED_DATA) STUB(hid_HidP_GetCaps, 2, HIDP_STATUS_INVALID_PREPARSED_DATA)
STUB(hid_HidP_GetData, 6, HIDP_STATUS_INVALID_PREPARSED_DATA) STUB(hid_HidP_GetValueCaps, 4, HIDP_STATUS_INVALID_PREPARSED_DATA)
STUB(hid_HidP_MaxDataListLength, 2, 0)

// ---------------- gdi32 ----------------
STUB(gdi32_ChoosePixelFormat, 2, 1) STUB(gdi32_SetPixelFormat, 3, 1) STUB(gdi32_SwapBuffers, 1, 1)
STUB(gdi32_CreateBitmap, 5, 0x4000) STUB(gdi32_DeleteObject, 1, 1) STUB(gdi32_GetObjectA, 3, 0)
SHIM(gdi32_GetDeviceCaps, 2) { uint32_t i = ARG(1); return (i == 88 || i == 90) ? 96 : i == 12 ? 32 : i == 116 ? 60 : 0; }   // LOGPIXELS, BITSPIXEL, VREFRESH
SHIM(gdi32_CreateDIBSection, 6) {
    uint32_t bmi = ARG(1); int32_t w = (int32_t)rd32(bmi + 4), h = (int32_t)rd32(bmi + 8); uint32_t bpp = rd16(bmi + 14);
    uint32_t size = (uint32_t)((w * (int32_t)bpp + 31) / 32 * 4) * (uint32_t)(h < 0 ? -h : h);
    uint32_t bits = gcalloc(1, size ? size : 4);
    if (ARG(3)) wr32(ARG(3), bits);
    return 0x4100;
}

// ---------------- opengl32 (the renderer used here is not OpenGL: nothing is drawn) ----------------
#define GL(name, n) STUB(opengl32_##name, n, 0)
GL(glBindTexture, 2) GL(glBlendFunc, 2) GL(glClear, 1) GL(glClearColor, 4) GL(glClearDepth, 2) GL(glClearStencil, 1)
GL(glColor4f, 4) GL(glColorMask, 4) GL(glColorPointer, 4) GL(glCopyTexSubImage2D, 8) GL(glCullFace, 1)
GL(glDeleteTextures, 2) GL(glDepthFunc, 1) GL(glDepthMask, 1) GL(glDisable, 1) GL(glDisableClientState, 1)
GL(glDrawArrays, 3) GL(glDrawBuffer, 1) GL(glDrawElements, 4) GL(glEnable, 1) GL(glEnableClientState, 1) GL(glFinish, 0)
GL(glFrontFace, 1) GL(glGenTextures, 2) GL(glGetBooleanv, 2) GL(glGetError, 0) GL(glGetFloatv, 2) GL(glGetIntegerv, 2)
GL(glGetString, 1) GL(glGetTexParameteriv, 3) GL(glIsTexture, 1) GL(glLoadIdentity, 0) GL(glLoadMatrixf, 1)
GL(glMatrixMode, 1) GL(glMultMatrixf, 1) GL(glNormalPointer, 3) GL(glPixelStorei, 2) GL(glPolygonMode, 2)
GL(glPolygonOffset, 2) GL(glReadBuffer, 1) GL(glReadPixels, 7) GL(glScissor, 4) GL(glStencilMask, 1)
GL(glTexCoordPointer, 4) GL(glTexImage2D, 9) GL(glTexParameterf, 3) GL(glTexParameteri, 3) GL(glTexSubImage2D, 9)
GL(glVertexPointer, 4) GL(glViewport, 4) GL(wglCreateContext, 1) GL(wglDeleteContext, 1) GL(wglGetCurrentContext, 0)
GL(wglGetCurrentDC, 0) GL(wglGetProcAddress, 1) GL(wglMakeCurrent, 2) GL(wglShareLists, 2)

// ---------------- user32 ----------------
// one display: the main screen as the game sees it
static void screen_size(uint32_t *w, uint32_t *h) { *w = 1920; *h = 1080; }
#define HMONITOR1 0x10001u
SHIM(user32_EnumDisplayDevicesA, 4) {
    if (ARG(0) || ARG(1) > 0) return 0;
    uint32_t d = ARG(2); memset(G2H(d + 4), 0, 420);
    put_a(d + 4, 32, "\\\\.\\DISPLAY1"); put_a(d + 36, 128, "Apple Display"); wr32(d + 164, 0x5);   // ATTACHED | PRIMARY
    return 1;
}
// DEVMODEA: dmSize 36, dmFields 40, dmBitsPerPel 104, dmPelsWidth 108, dmPelsHeight 112, dmDisplayFrequency 120
SHIM(user32_EnumDisplaySettingsA, 3) {
    static const uint32_t modes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}};
    uint32_t i = ARG(1), w, h, d = ARG(2);
    if (i == 0xFFFFFFFFu || i == 0xFFFFFFFEu) screen_size(&w, &h);   // current / registry settings
    else if (i < 4) { w = modes[i][0]; h = modes[i][1]; }
    else return 0;
    wr16(d + 36, 156); wr32(d + 40, 0x5C0000); wr32(d + 104, 32); wr32(d + 108, w); wr32(d + 112, h); wr32(d + 120, 60);
    return 1;
}
SHIM(user32_ChangeDisplaySettingsA, 2) { return 0; }   // DISP_CHANGE_SUCCESSFUL (the window adapts instead)
SHIM(user32_EnumDisplayMonitors, 4) {
    uint32_t w, h; screen_size(&w, &h);
    uint32_t r = gmalloc(16); wr32(r, 0); wr32(r + 4, 0); wr32(r + 8, w); wr32(r + 12, h);
    uint32_t args[4] = {HMONITOR1, 0, r, ARG(3)};
    if (ARG(2)) guest_call(c, ARG(2), 4, args);
    gfree(r);
    return 1;
}
SHIM(user32_MonitorFromWindow, 2) { return HMONITOR1; }
SHIM(user32_GetMonitorInfoA, 2) {
    uint32_t m = ARG(1), w, h; screen_size(&w, &h);
    wr32(m + 4, 0); wr32(m + 8, 0); wr32(m + 12, w); wr32(m + 16, h);
    wr32(m + 20, 0); wr32(m + 24, 0); wr32(m + 28, w); wr32(m + 32, h); wr32(m + 36, 1);   // MONITORINFOF_PRIMARY
    if (rd32(m) >= 72) put_a(m + 40, 32, "\\\\.\\DISPLAY1");
    return 1;
}
SHIM(user32_GetDesktopWindow, 0) { return 0x10000; }   // user32.c HWND_OF(0): no window of ours uses it
SHIM(user32_GetProcessWindowStation, 0) { return 0x100; }
SHIM(user32_GetThreadDesktop, 1) { return 0x200; }
// UOI_FLAGS (1): USEROBJECTFLAGS { fInherit, fReserved, dwFlags = WSF_VISIBLE }: an interactive desktop
static uint32_t user_object_info(CPU *c) {
    if (ARG(1) == 1 && ARG(3) >= 12) { wr32(ARG(2), 0); wr32(ARG(2) + 4, 0); wr32(ARG(2) + 8, 1); if (ARG(4)) wr32(ARG(4), 12); return 1; }
    if (ARG(4)) wr32(ARG(4), 0);
    return 0;
}
SHIM(user32_GetUserObjectInformationA, 5) { return user_object_info(c); }
SHIM(user32_GetUserObjectInformationW, 5) { return user_object_info(c); }
STUB(user32_AdjustWindowRectEx, 4, 1)
STUB(user32_CheckDlgButton, 3, 1) STUB(user32_IsDlgButtonChecked, 2, 0) STUB(user32_GetDlgItem, 2, 0)
STUB(user32_SendDlgItemMessageW, 5, 0) STUB(user32_SetDlgItemTextA, 3, 1) STUB(user32_SetDlgItemTextW, 3, 1)
STUB(user32_IsDialogMessageW, 2, 0)
STUB(user32_CreateDialogParamA, 5, 0) STUB(user32_CreateDialogParamW, 5, 0)
// Unity's screen selector: as if OK was pressed with its defaults
STUB(user32_DialogBoxParamA, 5, 1) STUB(user32_DialogBoxParamW, 5, 1)
STUB(user32_EndDialog, 2, 1)
SHIM(user32_CopyImage, 5) { return ARG(0); }
SHIM(user32_CopyRect, 2) { memcpy(G2H(ARG(0)), G2H(ARG(1)), 16); return 1; }
SHIM(user32_OffsetRect, 3) { uint32_t r = ARG(0); int32_t dx = (int32_t)ARG(1), dy = (int32_t)ARG(2);
    wr32(r, rd32(r) + (uint32_t)dx); wr32(r + 4, rd32(r + 4) + (uint32_t)dy); wr32(r + 8, rd32(r + 8) + (uint32_t)dx); wr32(r + 12, rd32(r + 12) + (uint32_t)dy); return 1; }
SHIM(user32_PtInRect, 3) { uint32_t r = ARG(0); int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2);
    return x >= (int32_t)rd32(r) && x < (int32_t)rd32(r + 8) && y >= (int32_t)rd32(r + 4) && y < (int32_t)rd32(r + 12); }
STUB(user32_CreateIconIndirect, 1, 0x5000) STUB(user32_DestroyCursor, 1, 1)
STUB(user32_LoadImageA, 6, 0x6000)
STUB(user32_DispatchMessageA, 1, 0)
STUB(user32_EnableWindow, 2, 0)
STUB(user32_EnumWindows, 2, 1)
SHIM(user32_GetAncestor, 2) { return ARG(0); }
STUB(user32_GetCaretBlinkTime, 0, 530)
STUB(user32_GetClipboardData, 1, 0) STUB(user32_IsClipboardFormatAvailable, 1, 0) STUB(user32_OpenClipboard, 1, 0)
STUB(user32_GetDC, 1, 0x7000) STUB(user32_ReleaseDC, 2, 1)
STUB(user32_GetFocus, 0, 0) STUB(user32_SetFocus, 1, 0)
STUB(user32_GetKeyState, 1, 0)
STUB(user32_GetMessageA, 4, 0)
STUB(user32_GetMessageExtraInfo, 0, 0)
STUB(user32_GetParent, 1, 0)
STUB(user32_GetRawInputData, 5, 0xFFFFFFFFu) STUB(user32_GetRawInputDeviceInfoW, 4, 0xFFFFFFFFu)
SHIM(user32_GetRawInputDeviceList, 3) { if (ARG(1)) wr32(ARG(1), 0); return 0; }
STUB(user32_RegisterRawInputDevices, 3, 1)
STUB(user32_GetWindowLongA, 2, 0) STUB(user32_GetWindowLongW, 2, 0) STUB(user32_SetWindowLongW, 3, 0)
SHIM(user32_GetWindowPlacement, 2) { wr32(ARG(1) + 8, 1); return 1; }   // showCmd SW_SHOWNORMAL
STUB(user32_IsWindowVisible, 1, 1)
SHIM(user32_MessageBoxW, 4) {
    char t[1024], m[2048]; w_to_utf8(WSTR(2), t, sizeof t); w_to_utf8(WSTR(1), m, sizeof m);
    rt_log("[user32] MessageBox \"%s\": %s", t, m); return 1;
}
STUB(user32_RegisterClassW, 1, 0xC101)
STUB(user32_UnregisterClassW, 2, 1)
STUB(user32_RegisterDeviceNotificationW, 3, 0x8000) STUB(user32_UnregisterDeviceNotification, 1, 1)
SHIM(user32_RegisterWindowMessageA, 1) { uint32_t h = 0; for (const char *p = STR(0); p && *p; p++) h = h * 31 + (uint8_t)*p; return 0xC000 + (h % 0x3FFF); }
STUB(user32_ReleaseCapture, 0, 1) STUB(user32_SetCapture, 1, 0)
STUB(user32_SendMessageTimeoutA, 7, 0)
STUB(user32_SetCursorPos, 2, 1)
STUB(user32_SetForegroundWindow, 1, 1)
STUB(user32_SetWindowTextW, 2, 1)
STUB(user32_SystemParametersInfoW, 4, 0)
STUB(user32_ValidateRect, 2, 1)
STUB(user32_WindowFromPoint, 2, 0)
void I_user32_PeekMessageA(CPU *c);
RAWSHIM(user32_PeekMessageW) { I_user32_PeekMessageA(c); }
// wsprintfA(buf, fmt, ...) (cdecl) and wvsprintfA(buf, fmt, va_list): the CRT's formatter (crt.c)
char *rt_gfmt(const char *fmt, uint32_t ap, int wide);
CSHIM(user32_wsprintfA) { char *s = rt_gfmt(STR(1), c->esp + 12, 0); size_t n = strlen(s); if (n > 1023) n = 1023; memcpy(G2H(ARG(0)), s, n); wr8(ARG(0) + (uint32_t)n, 0); free(s); return (uint32_t)n; }
SHIM(user32_wvsprintfA, 3) { char *s = rt_gfmt(STR(1), ARG(2), 0); size_t n = strlen(s); if (n > 1023) n = 1023; memcpy(G2H(ARG(0)), s, n); wr8(ARG(0) + (uint32_t)n, 0); free(s); return (uint32_t)n; }
