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
__attribute__((noreturn)) void rt_resume_at(CPU *c, uint32_t eip);
// Deliver a guest exception to the vectored handlers, the way Windows does for a fault or RaiseException: the
// EXCEPTION_RECORD, CONTEXT and EXCEPTION_POINTERS are built on the guest stack below esp; a handler that answers
// EXCEPTION_CONTINUE_EXECUTION (-1) has set the CONTEXT to continue from (Mono: the catch handler).
static __attribute__((noreturn)) void raise_guest(CPU *c, uint32_t code, uint32_t flags, uint32_t eip, uint32_t n, const uint32_t *params) {
    uint32_t sp = (c->esp - 0x800) & ~15u;
    uint32_t er = sp, ctx = sp + 0x80, ep = ctx + 0x2D0;
    memset(G2H(sp), 0, 0x2E0);
    wr32(er, code); wr32(er + 4, flags); wr32(er + 12, eip); wr32(er + 16, n > 15 ? 15 : n);
    for (uint32_t i = 0; i < n && i < 15; i++) wr32(er + 20 + 4 * i, params[i]);
    wr32(ctx, 0x10007);   // CONTEXT_i386 | CONTROL | INTEGER | SEGMENTS
    wr32(ctx + 156, c->edi); wr32(ctx + 160, c->esi); wr32(ctx + 164, c->ebx); wr32(ctx + 168, c->edx);
    wr32(ctx + 172, c->ecx); wr32(ctx + 176, c->eax); wr32(ctx + 180, c->ebp); wr32(ctx + 184, eip);
    wr32(ctx + 188, 0x1B); wr32(ctx + 192, 0x202); wr32(ctx + 196, c->esp); wr32(ctx + 200, 0x23);
    wr32(ctx + 144, 0x3B); wr32(ctx + 140, 0x0); wr32(ctx + 148, 0x23); wr32(ctx + 152, 0x23);
    wr32(ep, er); wr32(ep + 4, ctx);
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_EH_TRACE") != NULL;
    if (trace) rt_log("[seh] exception 0x%x at 0x%x (esp 0x%x)", code, eip, c->esp);
    pthread_mutex_lock(&veh_mu); int nh = nveh; uint32_t hs[MAXVEH]; memcpy(hs, veh, sizeof hs); pthread_mutex_unlock(&veh_mu);
    for (int i = 0; i < nh; i++) {
        c->esp = sp;
        uint32_t r = guest_call(c, hs[i], 1, &ep);
        if (r == 0xFFFFFFFFu) {   // EXCEPTION_CONTINUE_EXECUTION: from the CONTEXT
            c->edi = rd32(ctx + 156); c->esi = rd32(ctx + 160); c->ebx = rd32(ctx + 164); c->edx = rd32(ctx + 168);
            c->ecx = rd32(ctx + 172); c->eax = rd32(ctx + 176); c->ebp = rd32(ctx + 180); c->esp = rd32(ctx + 196);
            uint32_t at = rd32(ctx + 184);
            if (!at && rt_module_of(c->edx)) {
                // Mono (x86, Windows) sends a fault to its signal_exception_trampoline, which full AOT leaves
                // unset (0): it would push the faulting ip as a return address and call edx (handle_signal_exception)
                // with the exception object in eax. That call does not return (it resumes at the handler).
                PUSH(c, c->eax);
                PUSH(c, c->ecx);
                call_ind(c, c->edx);
                rt_log("[seh] handle_signal_exception returned"); abort();
            }
            rt_resume_at(c, at);
        }
    }
    c->esp = rd32(ctx + 196);
    rt_log("[seh] unhandled guest exception 0x%x at 0x%x", code, eip);
    void rt_guest_backtrace(CPU *c); rt_guest_backtrace(c);
    abort();
}
void N_null_fault(CPU *c, uint32_t eip, uint32_t addr) {
    uint32_t p[2] = {0, addr};   // a read (the kind is not known here)
    raise_guest(c, 0xC0000005u, 0, eip, 2, p);
}
SHIM(kernel32_RaiseException, 4) {
    uint32_t code = ARG(0), flags = ARG(1), n = ARG(2), pa = ARG(3), p[15];
    for (uint32_t i = 0; i < n && i < 15; i++) p[i] = rd32(pa + 4 * i);
    // MSVC's SetThreadName: a THREADNAME_INFO {0x1000, name, thread id, flags} for a debugger, raised inside a
    // __try whose __except takes it and does nothing. Without a debugger nothing else happens, so it returns; the
    // name goes to the host thread (seen in crash reports and Instruments).
    if (code == 0x406D1388u && n >= 3 && p[0] == 0x1000) {
        if (p[1] && (p[2] == 0xFFFFFFFFu || p[2] == rt_thread()->tid)) {
            char name[64]; uint32_t k = 0;
            for (; k < sizeof name - 1; k++) { name[k] = (char)rd8(p[1] + k); if (!name[k]) break; }
            name[k] = 0;
            pthread_setname_np(name);
        }
        return 0;
    }
    uint32_t eip = rd32(c->esp);
    c->esp += 4 + 16;   // as if returned: the context is the caller's
    raise_guest(c, code, flags, eip, n, p);
}
SHIM(kernel32_RtlUnwind, 4) { rt_fatal("RtlUnwind is not supported yet (from 0x%x)", rd32(c->esp)); }

// ---------------- resuming at an exception handler ----------------
static __thread RtResume *resume_top;
void rt_resume_push(CPU *c, RtResume *r, uint32_t func) { r->prev = resume_top; r->esp = c->esp; r->func = func; r->at = 0; resume_top = r; }
void rt_resume_pop(RtResume *r) { resume_top = r->prev; }
// Continue the guest at `eip` with the registers already in c (esp included): in the frame of the innermost
// resumable function whose frame holds that esp (its entry esp, at its return address, is above it). The host
// frames in between are dropped.
__attribute__((noreturn)) void rt_resume_at(CPU *c, uint32_t eip) {
    for (RtResume *r = resume_top; r; r = r->prev) {
        if (r->esp < c->esp) continue;
        resume_top = r;
        r->at = eip;
        static int trace = -1;
        if (trace < 0) trace = getenv("RT_EH_TRACE") != NULL;
        if (trace) rt_log("[eh] resume at 0x%x (esp 0x%x) in the frame of 0x%x", eip, c->esp, r->func);
        longjmp(r->jb, 1);
    }
    rt_log("[eh] no resumable frame holds esp 0x%x to continue at 0x%x", c->esp, eip);
    void rt_guest_backtrace(CPU *c); rt_guest_backtrace(c);
    abort();
}
// Mono's restore_context (MonoContext *ctx), in place of its precompiled code: eax ebx ecx edx ebp esp esi edi eip
void rt_mono_restore_context(CPU *c) {
    uint32_t x = ARG(0);
    c->eax = rd32(x); c->ebx = rd32(x + 4); c->ecx = rd32(x + 8); c->edx = rd32(x + 12);
    c->ebp = rd32(x + 16); c->esp = rd32(x + 20); c->esi = rd32(x + 24); c->edi = rd32(x + 28);
    rt_resume_at(c, rd32(x + 32));
}
