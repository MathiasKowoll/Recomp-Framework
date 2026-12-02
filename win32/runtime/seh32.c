// Structured exception handling and thread inspection for runtimes (Mono, its GC): vectored handlers, RaiseException,
// SuspendThread / GetThreadContext. First version: the handlers are kept, and what is not supported yet says so.
#include "rt32.h"

#define MAXVEH 16
static uint32_t veh[MAXVEH]; static int nveh;
static pthread_mutex_t veh_mu = PTHREAD_MUTEX_INITIALIZER;
SHIM(kernel32_AddVectoredExceptionHandler, 2) {
    pthread_mutex_lock(&veh_mu);
    uint32_t r = 0;
    if (nveh < MAXVEH) {
        if (ARG(0)) { memmove(veh + 1, veh, sizeof(uint32_t) * (size_t)nveh); veh[0] = ARG(1); } else veh[nveh] = ARG(1);
        nveh++; r = ARG(1);
    }
    pthread_mutex_unlock(&veh_mu);
    rt_log("[seh] vectored exception handler 0x%x added", ARG(1));
    return r;
}
SHIM(kernel32_RemoveVectoredExceptionHandler, 1) {
    pthread_mutex_lock(&veh_mu);
    for (int i = 0; i < nveh; i++) if (veh[i] == ARG(0)) { memmove(veh + i, veh + i + 1, sizeof(uint32_t) * (size_t)(nveh - i - 1)); nveh--; break; }
    pthread_mutex_unlock(&veh_mu);
    return 1;
}
SHIM(kernel32_RaiseException, 4) {
    rt_log("[seh] RaiseException(0x%x, flags 0x%x, %u args) from 0x%x: not supported yet", ARG(0), ARG(1), ARG(2), rd32(c->esp));
    void rt_guest_backtrace(CPU *c); rt_guest_backtrace(c);
    rt_fatal("unhandled guest exception 0x%x", ARG(0));
}
SHIM(kernel32_RtlUnwind, 4) { rt_fatal("RtlUnwind is not supported yet (from 0x%x)", rd32(c->esp)); }
SHIM(kernel32_SuspendThread, 1) { rt_log("[seh] SuspendThread(0x%x): not supported yet", ARG(0)); return 0xFFFFFFFFu; }
SHIM(kernel32_GetThreadContext, 2) { rt_log("[seh] GetThreadContext(0x%x): not supported yet", ARG(0)); return 0; }
SHIM(kernel32_SetThreadContext, 2) { rt_log("[seh] SetThreadContext(0x%x): not supported yet", ARG(0)); return 0; }
