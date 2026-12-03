// win32 runtime core: the guest address space, image loader, import binding, indirect dispatch, guest heap,
// threads/TEB, CPU helpers (CPUID, x87/SSE rounding, 80-bit floats) and crash reporting.
#include "rt32.h"
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <sys/ucontext.h>

int rt_verbose;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
void rt_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_mu);
    vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    pthread_mutex_unlock(&log_mu);
    va_end(ap);
}
void rt_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[rt] fatal: "); vfprintf(stderr, fmt, ap); fputc('\n', stderr);
    va_end(ap);
    abort();
}

// ---------------- guest address space ----------------
// The whole 4 GiB window is reserved PROT_NONE at GUEST_BASE. vm_* hands out 64 KiB-granular regions of it, the
// way VirtualAlloc does; everything the guest allocates (heap, stacks, TEBs) comes from there.
// The window is never re-mmapped after startup (only mprotect and madvise): a GPU buffer wrapping guest memory
// (rt_guest_window_hook, e.g. a Metal renderer's newBufferWithBytesNoCopy) would keep seeing the old pages. Released
// regions are marked dirty and zeroed when they are handed out again.
#define VM_GRAN   0x10000u
#define VM_LO     0x01000000u            // above the image (0x400000 + ~10 MB)
#define VM_HI     0xFF000000u            // host-function trampolines live above
#define VM_UNITS  ((VM_HI - VM_LO) / VM_GRAN)
static uint32_t vm_owner[VM_UNITS];      // unit -> first unit of its allocation + 1 (0 = free)
static uint32_t vm_len[VM_UNITS];        // at the first unit: allocation length in units
static uint8_t  vm_commit_prot[VM_UNITS];
static uint8_t  vm_dirty[VM_UNITS];      // released since its last use: zero it before handing it out
static pthread_mutex_t vm_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t vm_hint = 0;

static int host_prot(uint32_t p) {
    switch (p & 0xFF) {
    case 0x01: return PROT_NONE;                       // PAGE_NOACCESS
    case 0x02: case 0x10: case 0x20: return PROT_READ;  // READONLY, EXECUTE, EXECUTE_READ
    default:   return PROT_READ | PROT_WRITE;          // READWRITE, EXECUTE_READWRITE, WRITECOPY...
    }
}

static uint32_t gvm_alloc_(uint32_t addr, uint32_t size, int commit, uint32_t prot, int nozero);
uint32_t gvm_alloc(uint32_t addr, uint32_t size, int commit, uint32_t prot) { return gvm_alloc_(addr, size, commit, prot, 0); }
// a reservation the caller maps over at once (MAP_FIXED / mach_vm_remap): no zeroing of reused pages
uint32_t gvm_reserve_for_map(uint32_t size) { return gvm_alloc_(0, size, 0, 1, 1); }
static uint32_t gvm_alloc_(uint32_t addr, uint32_t size, int commit, uint32_t prot, int nozero) {
    if (!size) return 0;
    uint32_t units = (uint32_t)(((uint64_t)size + VM_GRAN - 1) / VM_GRAN);
    pthread_mutex_lock(&vm_mu);
    uint32_t first = 0;
    if (addr) {
        uint32_t u = (addr & ~(VM_GRAN - 1)) < VM_LO ? 0 : ((addr & ~(VM_GRAN - 1)) - VM_LO) / VM_GRAN;
        if (addr >= VM_LO && u < VM_UNITS && vm_owner[u]) {
            // commit inside an existing reservation
            uint32_t a0 = addr & ~0xFFFu, a1 = (uint32_t)(((uint64_t)addr + size + 0xFFF) & ~0xFFFull);
            if (commit) mprotect(G2H(a0), a1 - a0, host_prot(prot));
            pthread_mutex_unlock(&vm_mu);
            return addr & ~0xFFFu;
        }
        if (addr < VM_LO || u + units > VM_UNITS) { pthread_mutex_unlock(&vm_mu); return 0; }
        for (uint32_t k = 0; k < units; k++) if (vm_owner[u + k]) { pthread_mutex_unlock(&vm_mu); return 0; }
        first = u;
    } else {
        uint32_t run = 0, u = vm_hint, scanned = 0;
        for (; scanned < VM_UNITS; scanned++, u++) {
            if (u >= VM_UNITS) { u = 0; run = 0; }
            if (vm_owner[u]) { run = 0; continue; }
            if (++run == units) { first = u + 1 - units; break; }
        }
        if (run != units) { pthread_mutex_unlock(&vm_mu); return 0; }
        vm_hint = first + units;
    }
    for (uint32_t k = 0; k < units; k++) vm_owner[first + k] = first + 1;
    vm_len[first] = units;
    vm_commit_prot[first] = (uint8_t)prot;
    uint32_t ga = VM_LO + first * VM_GRAN;
    // fresh memory reads as zero, like VirtualAlloc's
    if (nozero) for (uint32_t k = 0; k < units; k++) vm_dirty[first + k] = 0;
    else for (uint32_t k = 0; k < units; k++)
        if (vm_dirty[first + k]) {
            uint8_t *h = G2H(ga + k * VM_GRAN);
            mprotect(h, VM_GRAN, PROT_READ | PROT_WRITE);
            madvise(h, VM_GRAN, MADV_FREE_REUSE);       // pages marked reusable can otherwise still be discarded later
            memset(h, 0, VM_GRAN); mprotect(h, VM_GRAN, PROT_NONE);
            vm_dirty[first + k] = 0;
        }
    if (commit) mprotect(G2H(ga), (size_t)units * VM_GRAN, host_prot(prot));
    pthread_mutex_unlock(&vm_mu);
    return ga;
}

int gvm_free(uint32_t addr) {
    if (addr < VM_LO || addr >= VM_HI) return 0;
    pthread_mutex_lock(&vm_mu);
    uint32_t u = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[u] || vm_owner[u] != u + 1) { pthread_mutex_unlock(&vm_mu); return 0; }
    uint32_t n = vm_len[u];
    for (uint32_t k = 0; k < n; k++) { vm_owner[u + k] = 0; vm_dirty[u + k] = 1; }
    mprotect(G2H(addr), (size_t)n * VM_GRAN, PROT_READ | PROT_WRITE);
    madvise(G2H(addr), (size_t)n * VM_GRAN, MADV_FREE_REUSABLE);    // give the pages back; zeroed on reuse
    mprotect(G2H(addr), (size_t)n * VM_GRAN, PROT_NONE);
    if (u < vm_hint) vm_hint = u;
    pthread_mutex_unlock(&vm_mu);
    return 1;
}

int gvm_protect(uint32_t addr, uint32_t size, uint32_t prot) {
    uint32_t a0 = addr & ~0xFFFu;
    uint64_t a1 = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
    return mprotect(G2H(a0), (size_t)(a1 - a0), host_prot(prot)) == 0;
}

// Inside an allocation the answer is the run of pages around addr with one host protection, as Windows reports a
// run of pages with the same state: a page that is only reserved is PROT_NONE and reads as MEM_RESERVE. A
// conservative GC walks down from a stack with VirtualQuery while the pages are committed read-write, and reads
// what it found (Mono's Boehm GC_get_stack_min), so reserved pages reported as committed are read and fault.
#include <mach/mach.h>
#include <mach/mach_vm.h>
// the host map entry holding guest address a: its read/write protection and guest range (-1: none)
static int host_region(uint32_t a, uint32_t *r0, uint32_t *r1) {
    mach_vm_address_t ra = (mach_vm_address_t)GUEST_BASE + a, want = ra;
    mach_vm_size_t rs = 0;
    vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
    if (mach_vm_region(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS || ra > want) return -1;
    uint64_t g0 = ra - GUEST_BASE, g1 = g0 + rs;
    *r0 = (uint32_t)g0; *r1 = g1 > 0xFFFFF000ull ? 0xFFFFF000u : (uint32_t)g1;
    return info.protection & (VM_PROT_READ | VM_PROT_WRITE);
}
int gvm_query(uint32_t addr, uint32_t *base, uint32_t *size, uint32_t *state, uint32_t *prot, uint32_t *alloc_base) {
    if (addr < VM_LO || addr >= VM_HI) { *base = addr & ~0xFFFFu; *size = VM_GRAN; *state = 0x10000; *prot = 1; *alloc_base = 0; return 1; }   // MEM_FREE
    uint32_t u = (addr - VM_LO) / VM_GRAN;
    if (!vm_owner[u]) {
        uint32_t e = u; while (e < VM_UNITS && !vm_owner[e]) e++;
        *base = VM_LO + u * VM_GRAN; *size = (e - u) * VM_GRAN; *state = 0x10000; *prot = 1; *alloc_base = 0; return 1;
    }
    uint32_t f = vm_owner[u] - 1;
    uint32_t a0 = VM_LO + f * VM_GRAN, a1 = a0 + vm_len[f] * VM_GRAN, cprot = vm_commit_prot[f] ? vm_commit_prot[f] : 4;
    *alloc_base = a0;
    // the host's map entries around addr with the same protection, clipped to the allocation
    uint32_t page = addr & ~0xFFFu, lo = page, hi = page + 0x1000, r0, r1;
    int hp = host_region(page, &r0, &r1);
    if (hp < 0) hp = 0;
    else {
        lo = r0 > a0 ? r0 : a0; hi = r1 < a1 ? r1 : a1;
        while (lo > a0 && host_region(lo - 1, &r0, &r1) == hp) lo = r0 > a0 ? r0 : a0;
        while (hi < a1 && host_region(hi, &r0, &r1) == hp) hi = r1 < a1 ? r1 : a1;
    }
    *base = lo; *size = hi - lo;
    if (hp == 0 && cprot != 1) { *state = 0x2000; *prot = 0; }   // MEM_RESERVE
    else { *state = 0x1000; *prot = hp == 0 ? 1 : hp == VM_PROT_READ ? 0x02 : cprot == 0x40 ? 0x40 : 0x04; }
    return 1;
}

// ---------------- guest heap ----------------
// Size classes of 16-byte steps up to 1 KiB, then powers of two up to 256 KiB, carved from 4 MiB arenas; larger
// blocks are their own vm regions. Each block has an 8-byte header {size class or 0xFFFF, size}.
#define NCLASS 80
static uint32_t heap_free[NCLASS];
static uint32_t arena_cur, arena_end;
static pthread_mutex_t heap_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t class_size(int k) { return k < 64 ? 16u * (uint32_t)(k + 1) : 1024u << (k - 63); }
static int size_class(uint32_t n) {
    if (n <= 1024) return n ? (int)((n + 15) / 16) - 1 : 0;
    int k = 64; uint32_t s = 2048;
    while (s < n) { s <<= 1; k++; }
    return k < NCLASS ? k : -1;
}
uint32_t gmalloc(uint32_t n) {
    int k = size_class(n);
    if (k < 0 || class_size(k) > 256 * 1024) {
        uint32_t a = gvm_alloc(0, n + 16, 1, 4);
        if (!a) return 0;
        wrs32(a + 8, 0xFFFF); wrs32(a + 12, n);   // same header slots (p-8, p-4) as class blocks
        return a + 16;   // 16-byte aligned like the x86 CRT
    }
    uint32_t cs = class_size(k);
    pthread_mutex_lock(&heap_mu);
    uint32_t p = heap_free[k];
    if (p) heap_free[k] = rds32(p);
    else {
        uint32_t need = cs + 16;
        if (arena_cur + need > arena_end) {
            uint32_t a = gvm_alloc(0, 4u << 20, 1, 4);
            if (!a) { pthread_mutex_unlock(&heap_mu); return 0; }
            arena_cur = a; arena_end = a + (4u << 20);
        }
        p = arena_cur + 16;
        arena_cur += need;
    }
    pthread_mutex_unlock(&heap_mu);
    wrs32(p - 8, (uint32_t)k); wrs32(p - 4, n);
    return p;
}
uint32_t gmsize(uint32_t p) { return p ? rds32(p - 4) : 0; }
void gfree(uint32_t p) {
    if (!p) return;
    uint32_t k = rds32(p - 8);
    if (k == 0xFFFF) { gvm_free(p - 16); return; }
    if (k >= NCLASS) { rt_log("[heap] free of bad pointer 0x%x", p); return; }
    pthread_mutex_lock(&heap_mu);
    wrs32(p, heap_free[k]); heap_free[k] = p;
    pthread_mutex_unlock(&heap_mu);
}
uint32_t gcalloc(uint32_t n, uint32_t sz) {
    uint64_t t = (uint64_t)n * sz;
    if (t > 0xFFFFFFF0u) return 0;
    uint32_t p = gmalloc((uint32_t)t);
    if (p) memset(G2H(p), 0, (size_t)t);
    return p;
}
uint32_t grealloc(uint32_t p, uint32_t n) {
    if (!p) return gmalloc(n);
    if (!n) { gfree(p); return 0; }
    uint32_t old = gmsize(p);
    uint32_t k = rds32(p - 8);
    if (k < NCLASS && n <= class_size((int)k)) { wrs32(p - 4, n); return p; }
    uint32_t q = gmalloc(n);
    if (!q) return 0;
    memcpy(G2H(q), G2H(p), old < n ? old : n);
    gfree(p);
    return q;
}
uint32_t gstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    uint32_t p = gmalloc((uint32_t)n);
    memcpy(G2H(p), s, n);
    return p;
}

// ---------------- host functions callable from the guest ----------------
// Import shims and runtime callbacks get synthetic guest addresses in [HOSTFN_BASE, +16*NHOSTFN): calling one
// (an IAT slot, a GetProcAddress result) dispatches to the native function.
#define HOSTFN_BASE 0xFF000000u
#define NHOSTFN 65536
static gfn hostfns[NHOSTFN];
static void (*hostfns_ctx[NHOSTFN])(CPU *, uintptr_t);
static uintptr_t hostctx[NHOSTFN];
static const char *hostnames[NHOSTFN];
static int nhostfn;
uint32_t rt_host_fn_ctx(void (*f)(CPU *, uintptr_t), uintptr_t ctx, const char *name) {
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN) rt_fatal("too many host functions");
    hostfns_ctx[i] = f; hostctx[i] = ctx; hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}
uint32_t rt_host_fn(gfn f, const char *name) {
    for (int i = 0; i < nhostfn; i++) if (hostfns[i] == f) return HOSTFN_BASE + 16u * (uint32_t)i;
    int i = __atomic_fetch_add(&nhostfn, 1, __ATOMIC_SEQ_CST);
    if (i >= NHOSTFN) rt_fatal("too many host functions");
    hostfns[i] = f; hostnames[i] = name;
    return HOSTFN_BASE + 16u * (uint32_t)i;
}

// ---------------- dispatch ----------------
gfn *rt_fast_dir[65536];

// the images: the exe (module 0) and the DLLs translated beside it (rt_register_module), each loaded on demand
typedef struct { GModule m; const char *file; int loaded, no_thread_calls; } RtModule;
#define MAXMODS 64
static RtModule mods[MAXMODS];
static int nmods;
static pthread_mutex_t mods_mu = PTHREAD_MUTEX_INITIALIZER;
void rt_register_module(const GModule *m, const char *file) {
    if (nmods + 1 >= MAXMODS) rt_fatal("too many modules");
    if (!nmods) nmods = 1;   // slot 0 is the exe
    mods[nmods++] = (RtModule){*m, file, 0};
}
static const RtModule *module_at(uint32_t a) {
    for (int i = 0; i < nmods; i++) if (mods[i].loaded && a >= mods[i].m.base && a < mods[i].m.base + mods[i].m.size) return &mods[i];
    return NULL;
}
static int func_index(const GModule *m, uint32_t a, int exact) {
    int lo = 0, hi = m->nfuncs - 1, best = -1;
    while (lo <= hi) { int k = (lo + hi) / 2; if (m->funcs[k].addr <= a) { best = k; lo = k + 1; } else hi = k - 1; }
    if (exact && (best < 0 || m->funcs[best].addr != a)) return -1;
    return best;
}

static const char *func_name(uint32_t a, char *buf, size_t n) {
    if (a >= HOSTFN_BASE && a < HOSTFN_BASE + 16u * NHOSTFN) {
        const char *s = hostnames[(a - HOSTFN_BASE) / 16];
        snprintf(buf, n, "%s", s ? s : "host fn"); return buf;
    }
    const RtModule *md = module_at(a);
    int k = md ? func_index(&md->m, a, 0) : -1;
    if (k < 0) snprintf(buf, n, "0x%x", a);
    else snprintf(buf, n, "%s%sF_%x+0x%x", md != &mods[0] ? md->m.name : "", md != &mods[0] ? ":" : "", md->m.funcs[k].addr, a - md->m.funcs[k].addr);
    return buf;
}

void rt_guest_backtrace(CPU *c);
static void guest_backtrace(CPU *c) { rt_guest_backtrace(c); }
void rt_guest_backtrace(CPU *c) {
    char b[96];
    fprintf(stderr, "[rt]   in %s  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n",
            func_name(c->fn, b, sizeof b), c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    fprintf(stderr, "[rt]   stack:");
    static int words = -1;   // RT_BT_WORDS: how many stack words to scan for return addresses (32)
    if (words < 0) words = getenv("RT_BT_WORDS") ? atoi(getenv("RT_BT_WORDS")) : 32;
    for (int k = 0; k < words; k++) {
        uint32_t a = c->esp + 4 * k;
        if (a < c->stack_lo || a + 4 > c->stack_hi) break;
        uint32_t v = rds32(a);
        if (module_at(v)) fprintf(stderr, " [%d]%s", k, func_name(v, b, sizeof b));
    }
    fprintf(stderr, "\n");
}

// runtime-generated guest code (rt_codegen.c) or another handler for addresses no image has: set by the runtime
// pieces that create guest code at run time; returns 0 if it does not know the address
int (*rt_dynamic_call)(CPU *c, uint32_t target);

void call_ind_slow(CPU *c, uint32_t t) {
    if (t >= HOSTFN_BASE && t < HOSTFN_BASE + 16u * NHOSTFN && (hostfns[(t - HOSTFN_BASE) / 16] || hostfns_ctx[(t - HOSTFN_BASE) / 16])) {
        uint32_t i = (t - HOSTFN_BASE) / 16;
        if (hostfns[i]) hostfns[i](c); else hostfns_ctx[i](c, hostctx[i]);
        c->esp += 4;   // the guest `ret` of a native function: pop the return address the caller pushed
        return;
    }
    const RtModule *md = module_at(t);
    if (md) { int k = func_index(&md->m, t, 1); if (k >= 0) { md->m.funcs[k].fn(c); return; } }
    if (rt_dynamic_call && rt_dynamic_call(c, t)) return;
    char b[96];
    fprintf(stderr, "[rt] indirect call/jump to unknown address 0x%x (return address %s)\n", t, func_name(rds32(c->esp), b, sizeof b));
    guest_backtrace(c);
    // after the game asked to quit (PostQuitMessage): a call through an object its teardown already freed, which
    // Windows' heap usually lets slip by (freed memory keeps its contents for a while): end the process cleanly
    extern volatile int rt_quitting;
    if (rt_quitting && !md) { fprintf(stderr, "[rt] the game is shutting down: exiting\n"); exit(0); }
    abort();
}

// `ret` in code that stores a jump target where its return address was (translator --ret-may-jump): a return
// address points after a call, never at the start of a function, so a popped function start (or code made at run
// time) is a jump there, which then returns for this frame
int rt_jump_target(uint32_t t) {
    const RtModule *md = module_at(t);
    int jump = md ? func_index(&md->m, t, 1) >= 0 : (t >= 0x01000000u && t < HOSTFN_BASE);
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_RETJUMP_TRACE") != NULL;
    if (trace) rt_log("[rt] trampoline ret: %s 0x%x", jump ? "jump to" : "return to", t);
    return jump;
}

void bad_insn(CPU *c, uint32_t a, const char *what) {
    char b[96];
    fprintf(stderr, "[rt] unsupported instruction at 0x%x (%s): %s\n", a, func_name(a, b, sizeof b), what);
    guest_backtrace(c);
    abort();
}
void bad_jump(CPU *c, uint32_t t, uint32_t from) {
    fprintf(stderr, "[rt] bad jump to 0x%x at 0x%x\n", t, from); guest_backtrace(c); abort();
}
void missing_func(CPU *c, uint32_t t, uint32_t from) {
    // not found by the translator's discovery: try the dispatch table (a start found only at run time is a bug
    // to report, so the translator can learn its pattern)
    char b[96];
    fprintf(stderr, "[rt] call to untranslated code 0x%x from 0x%x (%s)\n", t, from, func_name(from, b, sizeof b));
    guest_backtrace(c);
    abort();
}
void cpu_int(CPU *c, uint32_t a, int n) {
    if (n == 0x29) { fprintf(stderr, "[rt] __fastfail(%u) at 0x%x\n", c->ecx, a); guest_backtrace(c); abort(); }
    fprintf(stderr, "[rt] int 0x%x at 0x%x\n", n, a); guest_backtrace(c); abort();
}

static int lax = -1;
void unimpl_import(CPU *c, const char *name) {
    if (lax < 0) lax = getenv("RT_STRICT") == NULL;
    char b[96];
    if (!lax) {
        fprintf(stderr, "[rt] unimplemented import %s (called from %s)\n", name, func_name(rds32(c->esp), b, sizeof b));
        guest_backtrace(c);
        abort();
    }
    static const char *seen[2048]; static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == name) { c->eax = 0; return; }
    if (nseen < 2048) seen[nseen++] = name;
    fprintf(stderr, "[lax] %s (from %s) -> 0   (stdcall arguments are NOT popped)\n", name, func_name(rds32(c->esp), b, sizeof b));
    c->eax = 0;
}

// ---------------- CPU helpers ----------------
void cpu_cpuid(CPU *c) {
    uint32_t leaf = c->eax, a = 0, b = 0, cc = 0, d = 0;
    switch (leaf) {
    case 0: a = 1; b = 0x756e6547; d = 0x49656e69; cc = 0x6c65746e; break;   // "GenuineIntel", max leaf 1
    case 1:
        a = 0x000206A7;                    // family 6 model 42 (a Sandy Bridge-class part, before AVX use)
        b = (8u << 16) | (1u << 8);        // 8 logical processors, clflush 8*8
        cc = (1u << 0) | (1u << 9) | (1u << 13);   // SSE3, SSSE3, CMPXCHG16B
        d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 19) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;                             // FPU TSC CX8 CMOV CLFSH MMX FXSR SSE SSE2 (no SSE4/AVX: the translator doesn't do them)
    case 0x80000000: a = 0x80000004; break;
    case 0x80000002: case 0x80000003: case 0x80000004: {
        static const char brand[48] = "Apple Silicon (recompiled)";
        const uint32_t *w = (const uint32_t *)(brand + 16 * (leaf - 0x80000002));
        a = w[0]; b = w[1]; cc = w[2]; d = w[3];
        break;
    }
    default: break;
    }
    c->eax = a; c->ebx = b; c->ecx = cc; c->edx = d;
}

double fpu_round(CPU *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
double sse_round(CPU *c, double v) {
    switch ((c->mxcsr >> 13) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
double rd80(uint32_t a) {
    uint64_t m = rds64(a); uint16_t se = rds16(a + 8);
    int s = se >> 15, e = se & 0x7FFF;
    if (!e && !m) return s ? -0.0 : 0.0;
    if (e == 0x7FFF) return (m << 1) ? NAN : (s ? -INFINITY : INFINITY);
    double v = ldexp((double)m, e - 16383 - 63);
    return s ? -v : v;
}
void wr80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0; uint64_t m = 0;
    if (v != v) { se |= 0x7FFF; m = 0xC000000000000000ull; }
    else if (isinf(v)) { se |= 0x7FFF; m = 0x8000000000000000ull; }
    else if (v != 0) {
        int e; double f = frexp(fabs(v), &e);   // f in [0.5, 1)
        m = (uint64_t)ldexp(f, 64);
        se |= (uint16_t)(e - 1 + 16383);
    }
    wrs64(a, m); wrs16(a + 8, se);
}

// ---------------- debugging ----------------
uint32_t rt_watch_addr;
void rt_watch_bulk(uint32_t dst, uint32_t n, const char *who) {
    if (rt_watch_addr - dst < n) {
        CPU *c = rt_cpu(); char b[96];
        rt_log("[watch] %s writes 0x%x..0x%x over 0x%x (called from %s)", who, dst, dst + n, rt_watch_addr,
               c ? func_name(rds32(c->esp), b, sizeof b) : "?");
    }
}

// a place for debugger breakpoints: probes call it (e.g. when an object of interest is constructed)
__attribute__((noinline)) void rt_debug_hook(uint32_t a) { __asm__ volatile("" ::: "memory"); (void)a; }

// ---------------- threads and TEBs ----------------
static pthread_key_t thread_key;
uint32_t rt_peb, rt_process_heap;
static uint32_t next_tid = 0x100;
RtThread *rt_thread(void) { return pthread_getspecific(thread_key); }
CPU *rt_cpu(void) { RtThread *t = rt_thread(); return t ? t->cpu : NULL; }

uint32_t rt_teb_alloc(RtThread *t, uint32_t stack_lo, uint32_t stack_hi) {
    uint32_t teb = gvm_alloc(0, 0x2000, 1, 4);
    wr32(teb + 0x00, 0xFFFFFFFFu);        // ExceptionList: end of the SEH chain
    wr32(teb + 0x04, stack_hi);           // StackBase
    wr32(teb + 0x08, stack_lo);           // StackLimit
    wr32(teb + 0x18, teb);                // Self
    wr32(teb + 0x20, 0x10);               // ClientId.UniqueProcess
    wr32(teb + 0x24, t->tid);             // ClientId.UniqueThread
    wr32(teb + 0x2C, teb + 0x1000);       // ThreadLocalStoragePointer (static TLS array; the exe has none)
    wr32(teb + 0x30, rt_peb);             // ProcessEnvironmentBlock
    t->teb = teb;
    return teb;
}

RtThread *rt_thread_new(uint32_t stack_size) {
    RtThread *t = calloc(1, sizeof *t);
    CPU *c = calloc(1, sizeof *c);
    if (stack_size < 0x10000) stack_size = 0x100000;
    uint32_t stk = gvm_alloc(0, stack_size, 1, 4);
    if (!stk) rt_fatal("out of guest memory for a %u-byte stack", stack_size);
    c->stack_lo = stk; c->stack_hi = stk + stack_size;
    c->esp = c->stack_hi - 64;
    c->fcw = 0x27F;       // MSVC CRT default: double precision, round to nearest, all exceptions masked
    c->mxcsr = 0x1F80;
    c->thread = t;
    t->cpu = c;
    t->tid = __atomic_fetch_add(&next_tid, 4, __ATOMIC_SEQ_CST);
    c->fsbase = rt_teb_alloc(t, c->stack_lo, c->stack_hi);
    return t;
}
void rt_thread_attach(RtThread *t) { t->pt = pthread_self(); pthread_setspecific(thread_key, t); }

uint32_t guest_call(CPU *c, uint32_t addr, int nargs, const uint32_t *args) {
    uint32_t esp0 = c->esp;
    for (int i = nargs - 1; i >= 0; i--) PUSH(c, args[i]);
    PUSH(c, 0xFFFFFFF0u);   // return address nobody returns to (the C call returns instead)
    call_ind(c, addr);
    c->esp = esp0;          // cdecl or stdcall alike
    return c->eax;
}

// ---------------- crash reporting ----------------
static void crash_handler(int sig, siginfo_t *si, void *uc) {
    uintptr_t fa = (uintptr_t)si->si_addr;
    CPU *c = rt_cpu();
    fprintf(stderr, "\n[rt] signal %d at host address %p", sig, si->si_addr);
    if (fa >= GUEST_BASE && fa < GUEST_BASE + (1ull << 32)) {
        uint32_t ga = (uint32_t)(fa - GUEST_BASE), b, sz, st, pr, ab;
        fprintf(stderr, " (guest 0x%x)", ga);
        if (!module_at(ga) && gvm_query(ga, &b, &sz, &st, &pr, &ab))
            fprintf(stderr, "\n[rt]   memory there: %s, run 0x%x+0x%x, allocation at 0x%x", st == 0x10000 ? "free" : st == 0x2000 ? "reserved" : "committed", b, sz, ab);
    }
    fprintf(stderr, "\n");
    if (c) guest_backtrace(c);
    if (c && getenv("RT_CRASH_DUMP")) {   // the memory the guest registers point at (committed only)
        const char *nm[] = {"eax", "ecx", "edx", "ebx", "esi", "edi", "ebp"};
        uint32_t v[] = {c->eax, c->ecx, c->edx, c->ebx, c->esi, c->edi, c->ebp};
        for (int r = 0; r < 7; r++) {
            uint32_t a = (v[r] & ~3u) - 16, b, sz, st, pr, ab;
            if (a < 0x10000 || !(module_at(a) || (gvm_query(a, &b, &sz, &st, &pr, &ab) && st == 0x1000 && pr != 1 && a + 64 <= b + sz))) continue;
            fprintf(stderr, "[rt]   %s-16:", nm[r]);
            for (int k = 0; k < 16; k++) fprintf(stderr, " %08x", rd32(a + 4 * k));
            fprintf(stderr, "\n");
        }
    }
    {   // the faulting instruction and its caller: backtrace() starts at the interrupted frame's return address
        ucontext_t *u = uc;
        void *pc = (void *)u->uc_mcontext->__ss.__pc, *lr = (void *)u->uc_mcontext->__ss.__lr;
        Dl_info di;
        if (dladdr(pc, &di) && di.dli_sname) fprintf(stderr, "[rt]   pc %s+%ld", di.dli_sname, (long)((char *)pc - (char *)di.dli_saddr));
        if (dladdr(lr, &di) && di.dli_sname) fprintf(stderr, ", lr %s+%ld", di.dli_sname, (long)((char *)lr - (char *)di.dli_saddr));
        fprintf(stderr, "\n");
    }
    void *bt[32]; int n = backtrace(bt, 32); backtrace_symbols_fd(bt, n, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}

// ---------------- image loading ----------------
static void add_dispatch(const GModule *m) {
    int unaligned = 0;
    for (int i = 0; i < m->nfuncs; i++) {
        uint32_t a = m->funcs[i].addr;
        if (a & 15) { unaligned++; continue; }
        gfn **page = &rt_fast_dir[a >> 16];
        if (!*page) *page = calloc(4096, sizeof(gfn));
        (*page)[(a & 0xFFFF) >> 4] = m->funcs[i].fn;
    }
    if (rt_verbose) rt_log("[rt] dispatch: %s: %d functions, %d off the 16-byte grid", m->name, m->nfuncs, unaligned);
}

static void bind_imports(const GModule *m) {   // IAT slots -> host trampolines
    for (int i = 0; i < m->nimports; i++) wr32(m->imports[i].slot, rt_host_fn(m->imports[i].fn, m->imports[i].name));
}

static void load_image(const GModule *m, const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) rt_fatal("can't open the image %s: %s", path, strerror(errno));
    // header page (the CRT and Steam read the PE header through GetModuleHandle(NULL); GetProcAddress reads exports)
    mprotect(G2H(m->base), (m->size + 0xFFF) & ~0xFFFu, PROT_READ | PROT_WRITE);   // untouched: reads as zero
    pread(fd, G2H(m->base), 0x1000, 0);
    for (int i = 0; i < m->nsections; i++) {
        const GSection *s = &m->sections[i];
        uint32_t n = s->fsize < s->vsize ? s->fsize : s->vsize;
        if (!s->vsize) n = s->fsize;
        if (n && pread(fd, G2H(s->va), n, s->foff) != (ssize_t)n) rt_fatal("short read of section %s in %s", s->name, path);
    }
    close(fd);
}

// an image file: an absolute path, or found in the app's Resources, next to the binary, or one folder up
static const char *find_image(const char *file, char *out, size_t n) {
    if (file[0] == '/') return file;
    const char *rel[] = {"/../Resources/", "/", "/../"};
    for (int i = 0; i < 3; i++) {
        snprintf(out, n, "%s%s%s", rt_exe_dir, rel[i], file);
        if (access(out, R_OK) == 0) return out;
    }
    return NULL;
}

static int basename_match(const char *path, const char *file) {
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    const char *f = file;
    for (const char *p = file; *p; p++) if (*p == '/') f = p + 1;
    if (!strcasecmp(b, f)) return 1;
    size_t bl = strlen(b), fl = strlen(f);   // "mono" matches "mono.dll"
    return fl == bl + 4 && !strncasecmp(b, f, bl) && !strcasecmp(f + bl, ".dll");
}

void (*rt_on_module_load)(const char *file, uint32_t base);
// LoadLibrary of a translated DLL: its image is mapped (once), its imports bound and its DllMain run. Returns the
// module handle (its base), or 0 if no translated module has that file name.
uint32_t rt_load_module(const char *name) {
    pthread_mutex_lock(&mods_mu);
    RtModule *md = NULL;
    for (int i = 1; i < nmods; i++) if (basename_match(name, mods[i].file)) { md = &mods[i]; break; }
    if (!md) { pthread_mutex_unlock(&mods_mu); return 0; }
    if (md->loaded) { pthread_mutex_unlock(&mods_mu); return md->m.base; }
    char buf[2048]; const char *path = find_image(md->file, buf, sizeof buf);
    if (!path) rt_fatal("the image %s was not found next to %s", md->file, rt_exe_dir);
    load_image(&md->m, path);
    add_dispatch(&md->m);
    bind_imports(&md->m);
    md->loaded = 1;
    if (rt_on_module_load) rt_on_module_load(md->file, md->m.base);
    pthread_mutex_unlock(&mods_mu);
    rt_log("[rt] loaded %s at 0x%x (%d functions)", md->file, md->m.base, md->m.nfuncs);
    if (md->m.entry && md->m.entry != md->m.base) {   // DllMain(hinst, DLL_PROCESS_ATTACH, NULL)
        uint32_t args[3] = {md->m.base, 1, 0};
        CPU *c = rt_cpu();
        uint32_t r = guest_call(c, md->m.entry, 3, args);
        if (!r) rt_log("[rt] %s: DllMain refused to load (0)", md->file);
    }
    return md->m.base;
}
// DllMain(hinst, DLL_THREAD_ATTACH or DLL_THREAD_DETACH, NULL) of every loaded DLL, on the calling thread, the way
// Windows tells DLLs about a thread starting (before its start routine) and ending. Mono's GC registers threads
// there: a thread that later calls into managed code (mono_thread_attach) must have been seen by it.
void rt_thread_dll_notify(int reason) {
    uint32_t entry[64], base[64]; int n = 0;
    pthread_mutex_lock(&mods_mu);
    for (int i = 1; i < nmods && n < 64; i++)
        if (mods[i].loaded && !mods[i].no_thread_calls && mods[i].m.entry && mods[i].m.entry != mods[i].m.base) {
            entry[n] = mods[i].m.entry; base[n] = mods[i].m.base; n++;
        }
    pthread_mutex_unlock(&mods_mu);
    CPU *c = rt_cpu();
    if (!c) return;
    if (reason == 3) for (int i = n - 1; i >= 0; i--) { uint32_t a[3] = {base[i], 3, 0}; guest_call(c, entry[i], 3, a); }
    else for (int i = 0; i < n; i++) { uint32_t a[3] = {base[i], (uint32_t)reason, 0}; guest_call(c, entry[i], 3, a); }
}
// DisableThreadLibraryCalls(hinst): that DLL gets no thread notifications
int rt_module_no_thread_calls(uint32_t base) {
    for (int i = 1; i < nmods; i++) if (mods[i].loaded && mods[i].m.base == base) { mods[i].no_thread_calls = 1; return 1; }
    return 0;
}
// GetModuleHandle of a translated DLL: its handle if it is loaded
uint32_t rt_module_loaded(const char *name) {
    for (int i = 1; i < nmods; i++) if (mods[i].loaded && basename_match(name, mods[i].file)) return mods[i].m.base;
    return 0;
}
// the translated module whose image holds a (its handle), 0 if none
uint32_t rt_module_of(uint32_t a) { const RtModule *md = module_at(a); return md ? md->m.base : 0; }
const char *rt_module_file(uint32_t handle) {
    for (int i = 0; i < nmods; i++) if (mods[i].loaded && mods[i].m.base == handle) return i ? mods[i].file : rt_game.exe;
    return NULL;
}
// an export of a loaded translated module, by name or ordinal (name < 0x10000), through its export directory
uint32_t rt_module_export(uint32_t base, uint32_t name_or_ord) {
    if (!rt_module_file(base)) return 0;
    uint32_t pe = base + rd32(base + 0x3C);
    uint32_t dir = rd32(pe + 0x78), dsize = rd32(pe + 0x7C);
    if (!dir) return 0;
    uint32_t e = base + dir;
    uint32_t ordbase = rd32(e + 16), nf = rd32(e + 20), nn = rd32(e + 24);
    uint32_t af = base + rd32(e + 28), an = base + rd32(e + 32), ao = base + rd32(e + 36);
    uint32_t idx = 0xFFFFFFFFu;
    if (name_or_ord < 0x10000) idx = name_or_ord - ordbase;
    else {
        const char *want = G2H(name_or_ord);
        int lo = 0, hi = (int)nn - 1;   // names are sorted
        while (lo <= hi) {
            int k = (lo + hi) / 2;
            int cmp = strcmp(G2H(base + rd32(an + 4 * k)), want);
            if (!cmp) { idx = rd16(ao + 2 * k); break; }
            if (cmp < 0) lo = k + 1; else hi = k - 1;
        }
    }
    if (idx >= nf) return 0;
    uint32_t r = rd32(af + 4 * idx);
    if (!r || (r >= dir && r < dir + dsize)) return 0;   // forwarders are not supported
    return base + r;
}
// VirtualQuery (MEMORY_BASIC_INFORMATION at mbi): a loaded image is reported section by section (MEM_IMAGE, with
// the sections' protections: a conservative GC such as Mono's scans the writable ones as roots), everything else
// as the allocator knows it
int rt_vquery(uint32_t a, uint32_t mbi) {
    const RtModule *md = module_at(a);
    if (md) {
        const GModule *m = &md->m;
        uint32_t lo = m->base, hi = m->base + 0x1000, prot = 0x02;   // the header page
        if (a >= hi) {
            for (int i = 0; i < m->nsections; i++) {
                const GSection *s = &m->sections[i];
                uint32_t s0 = s->va & ~0xFFFu, s1 = (s->va + (s->vsize ? s->vsize : s->fsize) + 0xFFF) & ~0xFFFu;
                if (i + 1 < m->nsections) s1 = m->sections[i + 1].va & ~0xFFFu;
                else if (s1 < m->base + m->size) s1 = (m->base + m->size + 0xFFF) & ~0xFFFu;
                if (a >= s0 && a < s1) {
                    lo = s0; hi = s1;
                    int x = (s->flags & 0x20000000) != 0, w = (s->flags & 0x80000000) != 0;
                    prot = x ? (w ? 0x40 : 0x20) : (w ? 0x04 : 0x02);
                    break;
                }
            }
        }
        if ((a & ~0xFFFu) > lo) lo = a & ~0xFFFu;   // Windows: the run starts at the page queried
        wr32(mbi + 0, lo); wr32(mbi + 4, m->base); wr32(mbi + 8, 0x80); wr32(mbi + 12, hi - lo);
        wr32(mbi + 16, 0x1000); wr32(mbi + 20, prot); wr32(mbi + 24, 0x1000000);   // MEM_COMMIT, MEM_IMAGE
        return 1;
    }
    uint32_t base, size, state, prot, abase = 0;
    if (a < 0x01000000u) {   // below the allocator's range: free up to the next image (or the range's start)
        uint32_t next = 0x01000000u;
        for (int i = 0; i < nmods; i++) if (mods[i].loaded && mods[i].m.base > a && mods[i].m.base < next) next = mods[i].m.base;
        base = a & ~0xFFFu; size = next - base; state = 0x10000; prot = 1;
    } else {
        gvm_query(a, &base, &size, &state, &prot, &abase);
        // an image's reserved range that is not loaded yet, or the free run up to the next image
        for (int i = 0; i < nmods; i++) {
            const GModule *m = &mods[i].m;
            if (!mods[i].loaded && a >= m->base && a < m->base + m->size) { base = m->base; size = m->size; state = 0x2000; prot = 1; }
            else if (mods[i].loaded && m->base > base && m->base < base + size) size = m->base - base;
        }
    }
    // Windows: BaseAddress is the page queried and RegionSize runs from there (a GC takes page + size as a stack's top)
    if ((a & ~0xFFFu) > base) { size -= (a & ~0xFFFu) - base; base = a & ~0xFFFu; }
    wr32(mbi + 0, base); wr32(mbi + 4, state == 0x10000 ? 0 : abase); wr32(mbi + 8, state == 0x10000 ? 0 : 4);
    wr32(mbi + 12, size); wr32(mbi + 16, state); wr32(mbi + 20, state == 0x1000 ? prot : 0); wr32(mbi + 24, state == 0x10000 ? 0 : 0x20000);
    return 1;
}
// the loaded modules, for psapi: index 0 is the exe; returns 0 past the last
int rt_module_info(int i, uint32_t *base, uint32_t *size, uint32_t *entry, const char **file) {
    int k = -1;
    for (int j = 0; j < nmods; j++) if (mods[j].loaded && ++k == i) {
        *base = mods[j].m.base; *size = mods[j].m.size; *entry = mods[j].m.entry; *file = j ? mods[j].file : rt_game.exe;
        return 1;
    }
    return 0;
}
// every module's imports, for GetProcAddress on a Windows DLL (the shims the translator bound by name)
gfn rt_import_in_modules(const char *dll, const char *name, int (*match)(const char *full, const char *dll)) {
    for (int i = 0; i < nmods; i++) {
        const GModule *m = &mods[i].m;
        for (int k = 0; k < m->nimports; k++) {
            const char *bang = strchr(m->imports[k].name, '!');
            if (bang && !strcmp(bang + 1, name) && (!dll || match(m->imports[k].name, dll))) return m->imports[k].fn;
        }
    }
    return NULL;
}

static void process_init(void) {
    // PEB: BeingDebugged = 0, ImageBaseAddress, ProcessHeap, OS version 6.1 (Windows 7) for VerifyVersionInfo paths
    rt_peb = gvm_alloc(0, 0x1000, 1, 4);
    wr32(rt_peb + 0x08, gimage_base);
    rt_process_heap = 0x00350000u;   // a handle value; HeapAlloc ignores which heap
    wr32(rt_peb + 0x18, rt_process_heap);
    wr32(rt_peb + 0xA4, 6); wr32(rt_peb + 0xA8, 1); wr16(rt_peb + 0xAC, 7601);
}

char rt_game_dir[1024], rt_data_dir[1024], rt_exe_dir[1024];
// Launched from Finder or by Steam (stderr isn't a terminal): the log goes to ~/Library/Logs/<name>.log, with the
// previous sessions' logs kept as <name>.prev.log to .prev4.log (as the 64-bit runtime does); RT_LOG_STDERR=1 keeps it
// on stderr
void rt_log_to_file(const char *name) {
    if (isatty(2) || getenv("RT_LOG_STDERR")) return;   // RT_LOG_STDERR=1: scripts reading the output keep it
    char log[1100], a[1100], b[1100];
    snprintf(log, sizeof log, "%s/Library/Logs/%s.log", getenv("HOME") ? getenv("HOME") : "/tmp", name);
    int stem = (int)(strlen(log) - 4);
    for (int k = 4; k >= 2; k--) {   // prev3 -> prev4, prev2 -> prev3, prev -> prev2
        if (k == 2) snprintf(a, sizeof a, "%.*s.prev.log", stem, log);
        else snprintf(a, sizeof a, "%.*s.prev%d.log", stem, log, k - 1);
        snprintf(b, sizeof b, "%.*s.prev%d.log", stem, log, k);
        rename(a, b);
    }
    snprintf(a, sizeof a, "%.*s.prev.log", stem, log);
    rename(log, a);
    if (freopen(log, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
}
void (*rt_guest_window_hook)(void *base, uint64_t size);
int rt_game_main(int argc, char **argv);   // game.c: settings, then rt_run

#include <mach-o/dyld.h>
#include <libgen.h>
void rt_init(const char *image_path) {
    if (getenv("RT_WATCH")) rt_watch_addr = (uint32_t)strtoul(getenv("RT_WATCH"), NULL, 16);
    if (getenv("RT_VERBOSE")) rt_verbose = 1;
    pthread_key_create(&thread_key, NULL);
    { char exe[1024]; uint32_t n = sizeof exe; if (_NSGetExecutablePath(exe, &n) == 0) snprintf(rt_exe_dir, sizeof rt_exe_dir, "%s", dirname(exe)); }
    char found[2048];
    if (!image_path) {   // rt_game.image: app bundle Resources, next to the binary, one folder up (build/<binary>)
        const char *rel[] = {"/../Resources/", "/", "/../"};
        for (int i = 0; i < 3 && !image_path; i++) {
            snprintf(found, sizeof found, "%s%s%s", rt_exe_dir, rel[i], rt_game.image);
            if (access(found, R_OK) == 0) image_path = found;
        }
        if (!image_path) rt_fatal("the game image %s was not found next to %s (build it with the game project's Makefile)", rt_game.image, rt_exe_dir);
    }
    void *want = (void *)(uintptr_t)GUEST_BASE;
    // mapped read/write (lazily, nothing is committed) so a GPU API can wrap it, then protected
    void *m = mmap(want, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (m != want) rt_fatal("couldn't reserve the guest address space at %p (got %p)", want, m);
    if (rt_guest_window_hook) rt_guest_window_hook(m, 1ull << 32);
    mprotect(m, 1ull << 32, PROT_NONE);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    if (!nmods) nmods = 1;
    mods[0] = (RtModule){{"main", gfuncs, ngfuncs, gimports, ngimports, gsections, ngsections, gimage_base, gimage_size, gentry}, rt_game.image, 1};
    // an exe whose image reaches into the allocator's range keeps that part
    if (gimage_base + gimage_size > 0x01000000u && !gvm_alloc(0x01000000u, gimage_base + gimage_size - 0x01000000u, 0, 1))
        rt_fatal("the exe's address range above 0x01000000 is taken");
    // the DLLs' address ranges are kept free for them (they are translated for their own base)
    for (int i = 1; i < nmods; i++)
        if (mods[i].m.base >= 0x01000000u && !gvm_alloc(mods[i].m.base, mods[i].m.size, 0, 1))
            rt_fatal("the address range of %s (0x%x) is taken", mods[i].file, mods[i].m.base);
    load_image(&mods[0].m, image_path);
    add_dispatch(&mods[0].m);
    process_init();
    bind_imports(&mods[0].m);
}

void rt_cocoa_run(void (*fn)(void));
static void game_main(void);
void rt_run(void) { rt_cocoa_run(game_main); }   // AppKit keeps the main thread; the guest runs on a game thread
static void game_main(void) {
    RtThread *t = rt_thread_new(0x400000);   // 4 MiB main stack (the exe's SizeOfStackReserve is 1 MiB; be generous)
    rt_thread_attach(t);
    CPU *c = t->cpu;
    if (rt_verbose) rt_log("[rt] entering guest entry point 0x%x", gentry);
    guest_call(c, gentry, 0, NULL);
    rt_log("[rt] guest entry point returned 0x%x", c->eax);
    exit((int)c->eax);
}
