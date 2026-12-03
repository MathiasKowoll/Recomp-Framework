// The rest of the Windows API that runtimes such as Mono import: security (advapi32), COM memory and BSTRs, sockets
// (winsock answers "network down": no game here talks to the network through it), the process's modules (psapi),
// folders, timers. Calls on paths a game never takes fail the way Windows does when the feature is unavailable.
#include "rt32.h"
#include <sys/stat.h>
#include <arpa/inet.h>
#include <strings.h>

static void wtou(uint32_t w, char *out, size_t n) { if (w) w_to_utf8(gp(w), out, n); else if (n) out[0] = 0; }
static uint32_t put_w(uint32_t buf, uint32_t n, const char *s) {
    uint16_t w[1024]; utf8_to_w(s, w, 1024);
    uint32_t len = (uint32_t)w_len(w);
    if (len + 1 > n) return len + 1;
    memcpy(G2H(buf), w, 2 * (len + 1));
    return len;
}

// ---------------- advapi32 ----------------
#define ERROR_NO_TOKEN 1008
#define ERROR_CALL_NOT_IMPLEMENTED 120
SHIM(advapi32_CryptAcquireContextW, 5) { if (ARG(0)) wr32(ARG(0), 0x00C0FFEEu); return 1; }
SHIM(advapi32_CryptAcquireContextA, 5) { if (ARG(0)) wr32(ARG(0), 0x00C0FFEEu); return 1; }
SHIM(advapi32_CryptGenRandom, 3) { arc4random_buf(G2H(ARG(2)), ARG(1)); return 1; }
SHIM(advapi32_CryptReleaseContext, 2) { return 1; }
SHIM(advapi32_OpenProcessToken, 3) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_OpenThreadToken, 4) { LAST_ERROR = ERROR_NO_TOKEN; return 0; }
SHIM(advapi32_GetTokenInformation, 5) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_DuplicateToken, 3) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_ImpersonateLoggedOnUser, 1) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_RevertToSelf, 0) { return 1; }
SHIM(advapi32_AllocateAndInitializeSid, 11) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_FreeSid, 1) { return 0; }
SHIM(advapi32_CopySid, 3) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_GetLengthSid, 1) { return 0; }
SHIM(advapi32_LookupAccountSidW, 7) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_BuildTrusteeWithSidW, 2) { return 0; }
SHIM(advapi32_GetEffectiveRightsFromAclW, 3) { return ERROR_CALL_NOT_IMPLEMENTED; }
SHIM(advapi32_SetEntriesInAclW, 4) { return ERROR_CALL_NOT_IMPLEMENTED; }
SHIM(advapi32_GetNamedSecurityInfoW, 8) { return ERROR_CALL_NOT_IMPLEMENTED; }
SHIM(advapi32_SetNamedSecurityInfoW, 7) { return ERROR_CALL_NOT_IMPLEMENTED; }
SHIM(advapi32_CreateProcessWithLogonW, 11) { LAST_ERROR = ERROR_CALL_NOT_IMPLEMENTED; return 0; }
SHIM(advapi32_RegOpenKeyExW, 5) { return 2; }
SHIM(advapi32_RegQueryValueExW, 6) { return 2; }

// ---------------- ole32 / oleaut32 ----------------
SHIM(ole32_CoInitializeEx, 2) { return 0; }
SHIM(ole32_CoTaskMemRealloc, 2) { return grealloc(ARG(0), ARG(1)); }
SHIM(ole32_CoCreateFreeThreadedMarshaler, 2) { return 0x80004001u; }   // E_NOTIMPL
// BSTR: a 32-bit byte length before the characters, a 0 after them
static uint32_t bstr_alloc(const void *src, uint32_t bytes) {
    uint32_t p = gmalloc(bytes + 6);
    if (!p) return 0;
    wr32(p, bytes);
    if (src) memcpy(G2H(p + 4), src, bytes); else memset(G2H(p + 4), 0, bytes);
    wr16(p + 4 + bytes, 0);
    return p + 4;
}
SHIM(oleaut32_ord4, 2) { return bstr_alloc(gp(ARG(0)), 2 * ARG(1)); }   // SysAllocStringLen
SHIM(oleaut32_ord7, 1) { return ARG(0) ? rd32(ARG(0) - 4) / 2 : 0; }   // SysStringLen
// SAFEARRAY functions (COM interop marshalling): not supported
SHIM(oleaut32_ord15, 3) { return 0; }                      // SafeArrayCreate
SHIM(oleaut32_ord16, 1) { return 0x80004001u; }            // SafeArrayDestroy
SHIM(oleaut32_ord17, 1) { return 0; }                      // SafeArrayGetDim
SHIM(oleaut32_ord19, 3) { return 0x80004001u; }            // SafeArrayGetUBound
SHIM(oleaut32_ord20, 3) { return 0x80004001u; }            // SafeArrayGetLBound
SHIM(oleaut32_ord26, 3) { return 0x80004001u; }            // SafeArrayPutElement
SHIM(oleaut32_ord148, 1) { return 0x80004001u; }

// ---------------- winsock (by ordinal) ----------------
#define WSAENETDOWN 10050
static _Thread_local uint32_t wsa_error;
#define SOCK_FAIL(n) SHIM(ws2_32_ord##n, 0) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(ws2_32_ord8, 1) { return htonl(ARG(0)); }                 // htonl
SHIM(ws2_32_ord9, 1) { return htons((uint16_t)ARG(0)); }       // htons
SHIM(ws2_32_ord14, 1) { return ntohl(ARG(0)); }                // ntohl
SHIM(ws2_32_ord15, 1) { return ntohs((uint16_t)ARG(0)); }      // ntohs
SHIM(ws2_32_ord111, 0) { return wsa_error; }                   // WSAGetLastError
SHIM(ws2_32_ord112, 1) { wsa_error = ARG(0); return 0; }       // WSASetLastError
SHIM(ws2_32_ord11, 1) { struct in_addr a; return inet_aton(STR(0), &a) ? a.s_addr : 0xFFFFFFFFu; }   // inet_addr
SHIM(ws2_32_ord151, 2) { return 0; }                           // __WSAFDIsSet
// the rest fail with "network down": accept, bind, closesocket, connect, getpeername, getsockname, getsockopt,
// ioctlsocket, inet_ntoa, listen, recv, recvfrom, select, send, sendto, setsockopt, shutdown, socket, the host and
// service lookups, gethostname
#define SOCK_STUB(n, args) SHIM(ws2_32_ord##n, args) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SOCK_STUB(1, 3) SOCK_STUB(2, 3) SOCK_STUB(3, 1) SOCK_STUB(4, 3) SOCK_STUB(5, 3) SOCK_STUB(6, 3) SOCK_STUB(7, 5)
SOCK_STUB(10, 3) SOCK_STUB(13, 2) SOCK_STUB(16, 4) SOCK_STUB(17, 6) SOCK_STUB(18, 5) SOCK_STUB(19, 4)
SOCK_STUB(20, 6) SOCK_STUB(21, 5) SOCK_STUB(22, 2) SOCK_STUB(23, 3) SOCK_STUB(57, 2)
SHIM(ws2_32_ord12, 1) {                                         // inet_ntoa: one static buffer, as Windows' per thread
    static uint32_t buf; if (!buf) buf = gmalloc(16);
    uint32_t a = ARG(0);   // network order: the first byte in memory is the first number
    snprintf((char *)G2H(buf), 16, "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, a >> 24);
    return buf;
}
SHIM(ws2_32_ord51, 3) { wsa_error = WSAENETDOWN; return 0; }   // gethostbyaddr
SHIM(ws2_32_ord52, 1) { wsa_error = WSAENETDOWN; return 0; }   // gethostbyname
SHIM(ws2_32_ord53, 1) { return 0; }                            // getprotobyname
SHIM(ws2_32_ord55, 2) { return 0; }                            // getservbyname
SHIM(ws2_32_ord56, 2) { return 0; }                            // getservbyport
SHIM(ws2_32_WSACreateEvent, 0) { wsa_error = WSAENETDOWN; return 0; }
SHIM(ws2_32_WSACloseEvent, 1) { return 1; }
SHIM(ws2_32_WSAEventSelect, 3) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(ws2_32_WSAIoctl, 9) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(ws2_32_WSARecv, 7) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(ws2_32_WSASend, 7) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(ws2_32_WSASocketW, 6) { wsa_error = WSAENETDOWN; return 0xFFFFFFFFu; }
SHIM(mswsock_TransmitFile, 7) { wsa_error = WSAENETDOWN; return 0; }

// ---------------- psapi: this process's modules ----------------
int rt_module_info(int i, uint32_t *base, uint32_t *size, uint32_t *entry, const char **file);   // rt32.c
SHIM(psapi_EnumProcessModules, 4) {
    uint32_t cap = ARG(2) / 4, n = 0, b, s, e; const char *f;
    for (int i = 0; rt_module_info(i, &b, &s, &e, &f); i++, n++) if (n < cap) wr32(ARG(1) + 4 * n, b);
    if (ARG(3)) wr32(ARG(3), 4 * n);
    return 1;
}
SHIM(psapi_EnumProcesses, 3) { if (ARG(1) >= 4) wr32(ARG(0), 0x10); if (ARG(2)) wr32(ARG(2), 4); return 1; }
static const char *module_file(uint32_t h, uint32_t *size, uint32_t *entry) {
    uint32_t b, s, e; const char *f;
    for (int i = 0; rt_module_info(i, &b, &s, &e, &f); i++) if (b == h || (!h && i == 0)) { if (size) *size = s; if (entry) *entry = e; return f; }
    return NULL;
}
SHIM(psapi_GetModuleBaseNameW, 4) {
    const char *f = module_file(ARG(1), NULL, NULL); if (!f) return 0;
    const char *b = f; for (const char *p = f; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    uint32_t r = put_w(ARG(2), ARG(3), b); return r < ARG(3) ? r : 0;
}
SHIM(psapi_GetModuleFileNameExW, 4) {
    const char *f = module_file(ARG(1), NULL, NULL); if (!f) return 0;
    const char *b = f; for (const char *p = f; *p; p++) if (*p == '/') b = p + 1;
    char full[600]; snprintf(full, sizeof full, "%s\\%s", rt_game.win_dir, b);
    uint32_t r = put_w(ARG(2), ARG(3), full); return r < ARG(3) ? r : 0;
}
SHIM(psapi_GetModuleInformation, 4) {
    uint32_t size, entry; const char *f = module_file(ARG(1), &size, &entry);
    if (!f || ARG(3) < 12) return 0;
    wr32(ARG(2), ARG(1) ? ARG(1) : gimage_base); wr32(ARG(2) + 4, size); wr32(ARG(2) + 8, entry);
    return 1;
}

// ---------------- version, shell32, user32, winmm ----------------
SHIM(version_GetFileVersionInfoSizeW, 2) { LAST_ERROR = 1813; return 0; }   // ERROR_RESOURCE_TYPE_NOT_FOUND
SHIM(version_GetFileVersionInfoW, 4) { LAST_ERROR = 1813; return 0; }
SHIM(version_VerQueryValueW, 4) { return 0; }
SHIM(shell32_SHGetFolderPathW, 5) {
    // every folder is under the app's data folder, which rt_host_path maps back (rt_game.docs_dir -> rt_data_dir)
    put_w(ARG(4), 260, rt_game.docs_dir);
    mkdir(rt_data_dir, 0755);
    return 0;
}
SHIM(shell32_ShellExecuteExW, 1) { LAST_ERROR = 2; return 0; }
SHIM(user32_SendMessageTimeoutW, 7) { if (ARG(6)) wr32(ARG(6), 0); return 0; }
SHIM(user32_WaitForInputIdle, 2) { return 0; }
SHIM(winmm_timeGetDevCaps, 2) { if (ARG(1) >= 8) { wr32(ARG(0), 1); wr32(ARG(0) + 4, 1000000); } return 0; }
SHIM(winmm_timeSetEvent, 5) { return 0; }   // no multimedia timers
SHIM(winmm_timeKillEvent, 1) { return 0; }
