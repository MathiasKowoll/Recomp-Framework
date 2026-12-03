// Direct3D 11 / DXGI bridge: the 32-bit guest's d3d11 and dxgi COM calls -> a 64-bit host implementation of the
// standard d3d11.h / dxgi.h interfaces (DXVK native on KosmicKrisp).
//
// The same design as d3d9_bridge.cpp: every guest interface pointer is a com32 object wrapping a host interface
// pointer, and methods are forwarded by one generic routine from a signature string (one token per guest stack
// argument). The tables come from the headers' C vtables (tools/gen_d3d11_bridge.py -> d3d11_methods.inc, which
// lists the tokens); the methods written out here are the ones whose structs hold pointers, handles or SIZE_T (their
// layout differs between 32 and 64 bits) and Map/Unmap: mapped memory lives outside the guest's 4 GiB window, so a
// map goes through guest staging memory, copied in at Map when the guest may read it and back at Unmap.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dlfcn.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "native/wsi/native_host.h"
extern "C" {
#include "com32.h"
}

namespace {

#define D3D11_BRIDGE_ENUMS
#include "d3d11_methods.inc"
#undef D3D11_BRIDGE_ENUMS

// A mapped subresource. Normally an alias: the host pages DXVK mapped are remapped into a guest reservation (shared,
// not copied), so the guest writes straight into them. Staging copies are the fallback when the remap fails.
struct Stage {
    uint32_t guest = 0, size = 0, cap = 0;      // staging copy
    uint32_t alias = 0, alias_len = 0;          // guest reservation holding the alias
    uintptr_t alias_host = 0;                   // host page the alias starts at
    void *host = nullptr; uint32_t type = 0; bool mapped = false, aliased = false;
};
void alias_drop(Stage &s);

struct Wrap {
    ComObj base;
    IUnknown *host;
    int cls;
    std::map<uint32_t, Stage> stages;   // mapped subresources (resources only)
};

std::mutex g_mu;
std::map<std::pair<void *, int>, Wrap *> g_wraps;   // (host object, class) -> wrapper: one guest object per pair
int g_trace = -1;

ComClass *class_ptr(int k);

Wrap *unwrap_w(uint32_t g) { return g ? reinterpret_cast<Wrap *>(com_host(g)) : nullptr; }
void *unwrap(uint32_t g) {
    if (!g) return nullptr;
    Wrap *w = unwrap_w(g);
    if (!w) { rt_log("[d3d11] guest passed an object that isn't ours: 0x%x", g); return nullptr; }
    return w->host;
}

int resolve_class(void *host, int k);

// wrap a host interface (already AddRef'd by the host call that returned it)
uint32_t wrap(void *host, int k) {
    if (!host) return 0;
    k = resolve_class(host, k);
    std::lock_guard<std::mutex> l(g_mu);
    auto key = std::make_pair(host, k);
    auto it = g_wraps.find(key);
    if (it != g_wraps.end()) return it->second->base.guest;   // same object: the host counted a new reference
    Wrap *w = new Wrap();
    w->host = static_cast<IUnknown *>(host);
    w->cls = k;
    uint32_t g = com_wrap(&w->base, class_ptr(k));
    g_wraps[key] = w;
    return g;
}

void forget(Wrap *w) {
    {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_wraps.find(std::make_pair((void *)w->host, w->cls));
        if (it != g_wraps.end() && it->second == w) g_wraps.erase(it);
    }
    for (auto &s : w->stages) { if (s.second.guest) gfree(s.second.guest); alias_drop(s.second); }
    com_unwrap_free(&w->base);
    delete w;
}

void trace(const ComMethod *m, uint32_t r) {
    if (g_trace < 0) g_trace = getenv("RT_D3D11_TRACE") != NULL;
    if (g_trace) rt_log("[d3d11] %s(%s) -> 0x%x", m->name, m->sig, r);
}
uint32_t fail_log(const ComMethod *m, uint32_t r) {
    // DXGI_ERROR_NOT_FOUND ends enumerations, WAS_STILL_DRAWING is a busy map with DO_NOT_WAIT, S_FALSE isn't a failure
    // and CheckMultisampleQualityLevels answers E_INVALIDARG for a format it can't multisample
    if ((int32_t)r < 0 && r != 0x887A0002u && r != 0x887A000Au && !(r == 0x80070057u && !strcmp(m->name, "CheckMultisampleQualityLevels")))
        rt_log("[d3d11] %s failed: 0x%08x", m->name, r);
    trace(m, r);
    return r;
}

// RT_D3D11_SLOW=<ms>: every call that takes longer, with its time (where a frame's time goes: shader creation,
// pipeline compiles in draws, Present waiting)
double now() { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
double slow_ms() {
    static double v = -1;
    if (v < 0) { const char *e = getenv("RT_D3D11_SLOW"); v = e ? atof(e) : 0; }
    return v;
}
void slow_check(Wrap *w, const ComMethod *m, double t0) {
    double ms = (now() - t0) * 1000;
    if (ms >= slow_ms()) rt_log("[d3d11] slow: %s::%s %.1f ms", w->base.cls->name, m->name, ms);
}

// The CPU's own frame limit, behind the driver's present pacing (load_backend): Present waits for its turn on a fixed
// schedule of RT_TARGET_FPS (default 60, 0: off) frames a second, so the cap holds even when the driver presents
// sooner than it was asked to. A frame that is more than one interval late starts the schedule again rather than
// letting the next frames run to catch up. RT_FRAME_LIMIT=0 turns only this limit off.
void pace_frame() {
    static double interval = -1, next;
    if (interval < 0) {
        const char *t = getenv("RT_TARGET_FPS"), *l = getenv("RT_FRAME_LIMIT");
        int target = t ? atoi(t) : 60;
        interval = target > 0 && !(l && !strcmp(l, "0")) ? 1.0 / target : 0;
        if (interval) rt_log("[d3d11] frame limit: %d fps on the CPU", target);
    }
    if (!interval) return;
    double t = now();
    if (!next || t > next + interval) next = t;
    while (t < next) {
        double d = next - t;
        if (d > 0.0015) { struct timespec ts = {0, (long)((d - 0.001) * 1e9)}; nanosleep(&ts, nullptr); }
        else sched_yield();   // the last millisecond: a sleep can overshoot it
        t = now();
    }
    next += interval;
}

void windows_validate();
uint64_t g_draws;   // draw calls since the last FPS line
uint64_t g_creates, g_shaders;   // objects / shaders created since the last FPS line
uint64_t g_stats_maps();
uint32_t g_window_mb();
// RT_FPS_LOG=1: frames per second (Presents) every 5 seconds, with the slowest frame of the interval
void count_frame() {
    static int on = -1;
    if (on < 0) on = getenv("RT_FPS_LOG") != NULL;
    if (!on) return;
    static double t0, last, worst; static int n, over20; static uint64_t maps0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    double t = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (!t0) { t0 = last = t; return; }
    if (t - last > worst) worst = t - last;
    if (t - last > 0.020) over20++;
    last = t; n++;
    if (t - t0 >= 5.0) {
        size_t live; { std::lock_guard<std::mutex> l(g_mu); live = g_wraps.size(); }
        rt_log("[d3d11] %.1f fps (slowest frame %.1f ms, %d over 20 ms), per frame %.0f draws %.0f maps, created %llu (%llu shaders), %zu objects, windows %u MB",
               n / (t - t0), worst * 1000, over20, (double)g_draws / n, (double)(g_stats_maps() - maps0) / n,
               (unsigned long long)g_creates, (unsigned long long)g_shaders, live, g_window_mb());
        g_creates = g_shaders = 0; over20 = 0;
        maps0 = g_stats_maps();
        t0 = t; n = 0; worst = 0; g_draws = 0;
    }
}

// ---- generic forwarder ----
typedef uintptr_t U;
typedef uint32_t (*Fn)(void *, U, U, U, U, U, U, U, U, U, U, U, U, float, float, float, float);
void *vfn(IUnknown *o, int idx) { return (*reinterpret_cast<void ***>(o))[idx]; }

enum { MAXARR = 128 };   // D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT

uint32_t forward(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    U a[12] = {0};
    float f[4] = {0};
    int ai = 0, fi = 0, slot = 1;
    uint32_t last_u = 0, last_iid = 0;
    // interface outs: single (n = 0) or arrays (n entries)
    struct Out { uint32_t guest; int cls; uint32_t n; void *one; void **arr; } outs[4];
    int nout = 0;
    void *in_arr[2][MAXARR]; int narr = 0;
    void *out_arr[2][MAXARR]; int noarr = 0;
    const char *sig = m->sig;
    bool is_void = *sig == 'v';
    if (is_void) sig++;
    for (const char *s = sig; *s; s++, slot++) {
        uint32_t v = M(slot);
        switch (*s) {
        case 'u': a[ai++] = v; last_u = v; break;
        case 'i': a[ai++] = (U)(intptr_t)(int32_t)v; break;
        case 'f': f[fi++] = MF(slot); break;
        case 'p': a[ai++] = (U)gp(v); break;
        case 'g': a[ai++] = (U)gp(v); last_iid = v; break;
        case 'I': a[ai++] = (U)unwrap(v); break;
        case 'W': a[ai++] = (U)v; break;
        case 'n': a[ai++] = 0; break;
        case 'z': a[ai++] = 0; break;
        case 'A': {
            // D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL (and other out-of-range counts): the array isn't read
            if (!v || last_u > MAXARR) { a[ai++] = 0; break; }
            void **h = in_arr[narr++];
            for (uint32_t k = 0; k < last_u; k++) h[k] = unwrap(rd32(v + 4 * k));
            a[ai++] = (U)h;
            break;
        }
        case 'O': case 'Z': {
            int k = *++s - 0x30;
            if (!v) { a[ai++] = 0; break; }
            Out &o = outs[nout++];
            o.guest = v; o.cls = k; o.one = nullptr; o.arr = nullptr; o.n = 0;
            if (s[-1] == 'Z') {
                o.n = last_u > MAXARR ? MAXARR : last_u;
                o.arr = out_arr[noarr++];
                for (uint32_t q = 0; q < o.n; q++) o.arr[q] = nullptr;
                a[ai++] = (U)o.arr;
            } else a[ai++] = (U)&o.one;
            break;
        }
        case 'Q': {
            if (!v) { a[ai++] = 0; break; }
            Out &o = outs[nout++];
            o.guest = v; o.one = nullptr; o.arr = nullptr; o.n = 0;
            IID iid; memcpy(&iid, G2H(last_iid), sizeof iid);
            o.cls = class_for_iid(iid);
            if (o.cls < 0) {
                char b[64]; snprintf(b, sizeof b, "%08x-%04x-%04x", (unsigned)iid.Data1, iid.Data2, iid.Data3);
                rt_log("[d3d11] %s: interface %s isn't bridged", m->name, b);
                wr32(v, 0);
                return (uint32_t)E_NOINTERFACE;
            }
            a[ai++] = (U)&o.one;
            break;
        }
        default: rt_fatal("d3d11 bridge: bad signature %s", m->sig);
        }
    }
    if (w->cls == K_IDXGISwapChain && m->vidx == 8) { pace_frame(); count_frame(); windows_validate(); }   // IDXGISwapChain::Present
    else if (w->cls == K_ID3D11DeviceContext && ((m->vidx >= 12 && m->vidx <= 13) || (m->vidx >= 20 && m->vidx <= 21))) g_draws++;
    else if (w->cls == K_ID3D11Device && m->name[0] == 'C' && m->name[1] == 'r') { g_creates++; if (strstr(m->name, "Shader")) g_shaders++; }
    double t0 = slow_ms() ? now() : 0;
    uint32_t r = reinterpret_cast<Fn>(vfn(w->host, m->vidx))(w->host, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                                                              a[8], a[9], a[10], a[11], f[0], f[1], f[2], f[3]);
    if (t0) slow_check(w, m, t0);
    for (int k = 0; k < nout; k++) {
        Out &o = outs[k];
        if (o.arr) for (uint32_t q = 0; q < o.n; q++) wr32(o.guest + 4 * q, wrap(o.arr[q], o.cls));
        else wr32(o.guest, wrap(o.one, o.cls));
    }
    if (is_void) { trace(m, 0); return 0; }
    return fail_log(m, r);
}

// ---- IUnknown ----
uint32_t sp_AddRef(CPU *c, ComObj *self, const ComMethod *m) { return reinterpret_cast<Wrap *>(self)->host->AddRef(); }
uint32_t sp_Release(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    ULONG r = w->host->Release();
    if (r == 0) forget(w);
    return r;
}
uint32_t sp_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    Wrap *w = reinterpret_cast<Wrap *>(self);
    if (!M(1) || !M(2)) return E_POINTER;
    IID iid; memcpy(&iid, G2H(M(1)), sizeof iid);
    int k = class_for_iid(iid);
    if (k < 0) {
        static std::mutex mu; static std::unordered_set<uint32_t> seen;
        std::lock_guard<std::mutex> l(mu);
        if (seen.insert(iid.Data1).second)
            rt_log("[d3d11] %s::QueryInterface(%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x): not bridged",
                   w->base.cls->name, (unsigned)iid.Data1, iid.Data2, iid.Data3, iid.Data4[0], iid.Data4[1],
                   iid.Data4[2], iid.Data4[3], iid.Data4[4], iid.Data4[5], iid.Data4[6], iid.Data4[7]);
        wr32(M(2), 0);
        return (uint32_t)E_NOINTERFACE;
    }
    void *out = nullptr;
    HRESULT hr = w->host->QueryInterface(iid, &out);
    if (FAILED(hr)) { wr32(M(2), 0); return (uint32_t)hr; }
    wr32(M(2), wrap(out, k == K_IUnknown ? w->cls : k));
    return 0;
}
uint32_t sp_Unsupported(CPU *c, ComObj *self, const ComMethod *m) {
    rt_log("[d3d11] %s::%s is not bridged", self->cls->name, m->name);
    return (uint32_t)E_NOTIMPL;
}

// ---- structs with pointers ----
// D3D11_SUBRESOURCE_DATA: {const void *pSysMem; UINT SysMemPitch, SysMemSlicePitch}, 12 bytes in the guest
std::vector<D3D11_SUBRESOURCE_DATA> init_data(uint32_t g, uint32_t n) {
    std::vector<D3D11_SUBRESOURCE_DATA> v(n);
    for (uint32_t k = 0; k < n; k++) {
        v[k].pSysMem = gp(rd32(g + 12 * k)); v[k].SysMemPitch = rd32(g + 12 * k + 4); v[k].SysMemSlicePitch = rd32(g + 12 * k + 8);
    }
    return v;
}
uint32_t full_chain(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = w > h ? w : h; if (d > m) m = d;
    uint32_t n = 1; while (m > 1) { m >>= 1; n++; }
    return n;
}
uint32_t sp_CreateBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    g_creates++;
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    if (M(2)) init = init_data(M(2), 1);
    ID3D11Buffer *b = nullptr;
    HRESULT hr = d->CreateBuffer((const D3D11_BUFFER_DESC *)gp(M(1)), M(2) ? init.data() : nullptr, M(3) ? &b : nullptr);
    if (M(3)) wr32(M(3), wrap(b, K_ID3D11Buffer));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_CreateTexture1D(CPU *c, ComObj *self, const ComMethod *m) {
    g_creates++;
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    auto *desc = (const D3D11_TEXTURE1D_DESC *)gp(M(1));
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    if (M(2) && desc) init = init_data(M(2), (desc->MipLevels ? desc->MipLevels : full_chain(desc->Width, 1, 1)) * desc->ArraySize);
    ID3D11Texture1D *t = nullptr;
    HRESULT hr = d->CreateTexture1D(desc, M(2) ? init.data() : nullptr, M(3) ? &t : nullptr);
    if (M(3)) wr32(M(3), wrap(t, K_ID3D11Texture1D));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_CreateTexture2D(CPU *c, ComObj *self, const ComMethod *m) {
    g_creates++;
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    auto *desc = (const D3D11_TEXTURE2D_DESC *)gp(M(1));
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    if (M(2) && desc) init = init_data(M(2), (desc->MipLevels ? desc->MipLevels : full_chain(desc->Width, desc->Height, 1)) * desc->ArraySize);
    ID3D11Texture2D *t = nullptr;
    HRESULT hr = d->CreateTexture2D(desc, M(2) ? init.data() : nullptr, M(3) ? &t : nullptr);
    if (M(3)) wr32(M(3), wrap(t, K_ID3D11Texture2D));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_CreateTexture3D(CPU *c, ComObj *self, const ComMethod *m) {
    g_creates++;
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    auto *desc = (const D3D11_TEXTURE3D_DESC *)gp(M(1));
    std::vector<D3D11_SUBRESOURCE_DATA> init;
    if (M(2) && desc) init = init_data(M(2), desc->MipLevels ? desc->MipLevels : full_chain(desc->Width, desc->Height, desc->Depth));
    ID3D11Texture3D *t = nullptr;
    HRESULT hr = d->CreateTexture3D(desc, M(2) ? init.data() : nullptr, M(3) ? &t : nullptr);
    if (M(3)) wr32(M(3), wrap(t, K_ID3D11Texture3D));
    return fail_log(m, (uint32_t)hr);
}
// D3D11_INPUT_ELEMENT_DESC: {LPCSTR SemanticName; UINT SemanticIndex, Format, InputSlot, AlignedByteOffset,
// InputSlotClass, InstanceDataStepRate}, 28 bytes in the guest
uint32_t sp_CreateInputLayout(CPU *c, ComObj *self, const ComMethod *m) {
    g_creates++;
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    uint32_t g = M(1), n = M(2);
    std::vector<D3D11_INPUT_ELEMENT_DESC> e(n);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t b = g + 28 * k;
        e[k].SemanticName = (LPCSTR)gp(rd32(b)); e[k].SemanticIndex = rd32(b + 4); e[k].Format = (DXGI_FORMAT)rd32(b + 8);
        e[k].InputSlot = rd32(b + 12); e[k].AlignedByteOffset = rd32(b + 16);
        e[k].InputSlotClass = (D3D11_INPUT_CLASSIFICATION)rd32(b + 20); e[k].InstanceDataStepRate = rd32(b + 24);
    }
    ID3D11InputLayout *il = nullptr;
    HRESULT hr = d->CreateInputLayout(e.data(), n, gp(M(3)), M(4), M(5) ? &il : nullptr);
    if (M(5)) wr32(M(5), wrap(il, K_ID3D11InputLayout));
    return fail_log(m, (uint32_t)hr);
}
// D3D11_SO_DECLARATION_ENTRY: {UINT Stream; LPCSTR SemanticName; UINT SemanticIndex; BYTE StartComponent,
// ComponentCount, OutputSlot}, 16 bytes in the guest
uint32_t sp_CreateGSWithSO(CPU *c, ComObj *self, const ComMethod *m) {
    auto *d = reinterpret_cast<ID3D11Device *>(reinterpret_cast<Wrap *>(self)->host);
    uint32_t g = M(3), n = M(4);
    std::vector<D3D11_SO_DECLARATION_ENTRY> e(n);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t b = g + 16 * k;
        e[k].Stream = rd32(b); e[k].SemanticName = (LPCSTR)gp(rd32(b + 4)); e[k].SemanticIndex = rd32(b + 8);
        e[k].StartComponent = rd8(b + 12); e[k].ComponentCount = rd8(b + 13); e[k].OutputSlot = rd8(b + 14);
    }
    ID3D11GeometryShader *gs = nullptr;
    HRESULT hr = d->CreateGeometryShaderWithStreamOutput(gp(M(1)), M(2), e.data(), n, (const UINT *)gp(M(5)), M(6), M(7),
                                                         (ID3D11ClassLinkage *)unwrap(M(8)), M(9) ? &gs : nullptr);
    if (M(9)) wr32(M(9), wrap(gs, K_ID3D11GeometryShader));
    return fail_log(m, (uint32_t)hr);
}

// ---- maps: guest staging memory ----
bool block_compressed(DXGI_FORMAT f) {
    return (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) || (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB);
}
// the bytes a map of this subresource covers, from the pitches the host returned
uint32_t mapped_size(ID3D11Resource *r, uint32_t sub, const D3D11_MAPPED_SUBRESOURCE &mp) {
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: { D3D11_BUFFER_DESC d; static_cast<ID3D11Buffer *>(r)->GetDesc(&d); return d.ByteWidth; }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: return mp.RowPitch;
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
        D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D *>(r)->GetDesc(&d);
        uint32_t levels = d.MipLevels ? d.MipLevels : 1, h = d.Height >> (sub % levels);
        if (!h) h = 1;
        return mp.RowPitch * (block_compressed(d.Format) ? (h + 3) / 4 : h);
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
        D3D11_TEXTURE3D_DESC d; static_cast<ID3D11Texture3D *>(r)->GetDesc(&d);
        uint32_t levels = d.MipLevels ? d.MipLevels : 1, z = d.Depth >> (sub % levels);
        if (!z) z = 1;
        return mp.DepthPitch * z;
    }
    default: return 0;
    }
}
struct MapStats { uint64_t maps, bytes_in, bytes_out, remaps, aliased; } g_stats;

// the host pages [hb, hb + len) shared at the stage's guest reservation (reused while the host pages stay the same;
// DXVK renames a buffer on WRITE_DISCARD, so a discard usually costs one remap)
void alias_drop(Stage &s) {
    if (!s.alias) return;
    // detach the shared pages first: gvm_free gives its pages back to the system, which would discard DXVK's memory
    mmap(G2H(s.alias), s.alias_len, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
    gvm_free(s.alias);
    s.alias = 0; s.alias_len = 0; s.alias_host = 0;
}
// Shared windows: DXVK suballocates buffers from big chunks of mapped memory and renames a buffer on every
// WRITE_DISCARD, so the host pointer moves around inside a chunk. Each window (up to 16 MiB of one host map entry,
// 16 MiB aligned) is aliased once and reused; a lookup checks that the host entry is still the same VM object
// (DXVK may free a chunk and get another at the same address).
struct Window { uintptr_t h0, h1; uint32_t guest; uint32_t obj; };
std::mutex g_win_mu;
std::map<uintptr_t, Window> g_windows;   // by h0
uint32_t g_window_bytes;
enum : uintptr_t { WIN = 16u << 20 };
const uint32_t WINDOW_BUDGET = 768u << 20;   // guest address space the windows may take
// the host map entry holding a: its range and VM object id (0: none)
uint32_t host_entry(uintptr_t a, uintptr_t *e0, uintptr_t *e1) {
    mach_vm_address_t ra = a; mach_vm_size_t rs = 0;
    vm_region_top_info_data_t info; mach_msg_type_number_t cnt = VM_REGION_TOP_INFO_COUNT; mach_port_t obj = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &ra, &rs, VM_REGION_TOP_INFO, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS || ra > a) return 0;
    *e0 = (uintptr_t)ra; *e1 = (uintptr_t)(ra + rs);
    return info.obj_id ? info.obj_id : 1;
}
void window_drop(Window &w) {
    mmap(G2H(w.guest), w.h1 - w.h0, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0);
    gvm_free(w.guest);
    g_window_bytes -= (uint32_t)(w.h1 - w.h0);
}
// Lookups don't ask the kernel: once per frame (Present) every window's host entry is checked against the VM
// object it was made from, and stale windows are dropped (a chunk DXVK freed and got back at the same address).
uint64_t g_win_hits, g_win_misses, g_win_stale, g_win_cross, g_win_new;
void windows_validate() {
    std::lock_guard<std::mutex> l(g_win_mu);
    for (auto it = g_windows.begin(); it != g_windows.end();) {
        uintptr_t e0, e1;
        uint32_t obj = host_entry(it->second.h0, &e0, &e1);
        if (obj != it->second.obj || it->second.h1 > e1) { g_win_stale++; window_drop(it->second); it = g_windows.erase(it); }
        else ++it;
    }
}
// guest address of host p..p+n through a shared window, or 0
uint32_t window_map(void *p, uint32_t n) {
    uintptr_t a = (uintptr_t)p;
    {
        std::lock_guard<std::mutex> l(g_win_mu);
        auto it = g_windows.upper_bound(a);   // the last window starting at or below a
        if (it != g_windows.begin()) {
            --it;
            if (a + n <= it->second.h1) { g_win_hits++; return it->second.guest + (uint32_t)(a - it->second.h0); }
        }
    }
    g_win_misses++;
    uintptr_t e0, e1;
    uint32_t obj = host_entry(a, &e0, &e1);
    if (!obj || a + n > e1) return 0;
    std::lock_guard<std::mutex> l(g_win_mu);
    uintptr_t w0 = a & ~(WIN - 1);
    if (w0 < e0) w0 = e0;
    auto it = g_windows.find(w0);
    if (it != g_windows.end()) {
        Window &w = it->second;
        if (w.obj == obj && a + n <= w.h1) return w.guest + (uint32_t)(a - w.h0);
        window_drop(w);   // another object now, or too short
        g_windows.erase(it);
    }
    uintptr_t w1 = (a & ~(WIN - 1)) + WIN;
    if (w1 > e1) w1 = e1;
    if (a + n > w1) { g_win_cross++; return 0; }   // crosses a window boundary: the per-stage alias handles it
    g_win_new++;
    uint32_t len = (uint32_t)(w1 - w0);
    if (g_window_bytes + len > WINDOW_BUDGET) {   // over budget: start over (live maps keep their own pages)
        for (auto &kv : g_windows) window_drop(kv.second);
        g_windows.clear();
    }
    uint32_t g = gvm_reserve_for_map(len);
    if (!g) return 0;
    mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)G2H(g);
    vm_prot_t cur, max;
    if (mach_vm_remap(mach_task_self(), &dst, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                      (mach_vm_address_t)w0, FALSE, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS) {
        gvm_free(g);
        return 0;
    }
    g_windows[w0] = Window{w0, w1, g, obj};
    g_window_bytes += len;
    g_stats.remaps++;
    return g + (uint32_t)(a - w0);
}
bool alias_map(Stage &s, void *p, uint32_t n) {
    static int off = -1;
    if (off < 0) off = getenv("RT_D3D11_NO_ALIAS") != NULL;
    if (off || !n) return false;
    uintptr_t pg = vm_page_size, hb = (uintptr_t)p & ~(pg - 1);
    uint32_t len = (uint32_t)((((uintptr_t)p + n - hb) + pg - 1) & ~(pg - 1));
    if (s.alias && s.alias_host == hb && s.alias_len >= len) return true;
    if (s.alias_len < len) {
        alias_drop(s);
        s.alias = gvm_reserve_for_map(len);
        if (!s.alias) return false;
        s.alias_len = (len + 0xFFFFu) & ~0xFFFFu;
    }
    mach_vm_address_t dst = (mach_vm_address_t)(uintptr_t)G2H(s.alias);
    vm_prot_t cur, max;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &dst, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                     (mach_vm_address_t)hb, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("[d3d11] mach_vm_remap failed (%d): maps are copied", kr);
        alias_drop(s);
        return false;
    }
    s.alias_host = hb;
    g_stats.remaps++;
    return true;
}
// Map(ID3D11Resource*, UINT Subresource, D3D11_MAP, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE*)
uint32_t sp_Map(CPU *c, ComObj *self, const ComMethod *m) {
    auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(reinterpret_cast<Wrap *>(self)->host);
    Wrap *rw = unwrap_w(M(1));
    if (!rw) return (uint32_t)E_INVALIDARG;
    auto *res = reinterpret_cast<ID3D11Resource *>(rw->host);
    uint32_t sub = M(2), type = M(3), flags = M(4), out = M(5);
    D3D11_MAPPED_SUBRESOURCE mp = {};
    HRESULT hr = ctx->Map(res, sub, (D3D11_MAP)type, flags, &mp);
    if (FAILED(hr)) { if (out) { wr32(out, 0); wr32(out + 4, 0); wr32(out + 8, 0); } return fail_log(m, (uint32_t)hr); }
    uint32_t size = mapped_size(res, sub, mp);
    Stage &s = rw->stages[sub];
    g_stats.maps++;
    static int nowin = -1;
    if (nowin < 0) nowin = getenv("RT_D3D11_NO_ALIAS") != NULL;
    uint32_t wg = nowin ? 0 : window_map(mp.pData, size);
    if (wg) {
        s.size = size; s.host = mp.pData; s.type = type; s.mapped = true; s.aliased = true;
        g_stats.aliased++;
        if (out) { wr32(out, wg); wr32(out + 4, mp.RowPitch); wr32(out + 8, mp.DepthPitch); }
        trace(m, (uint32_t)hr);
        return (uint32_t)hr;
    }
    if (alias_map(s, mp.pData, size)) {
        s.size = size; s.host = mp.pData; s.type = type; s.mapped = true; s.aliased = true;
        g_stats.aliased++;
        if (out) { wr32(out, s.alias + (uint32_t)((uintptr_t)mp.pData - s.alias_host)); wr32(out + 4, mp.RowPitch); wr32(out + 8, mp.DepthPitch); }
        trace(m, (uint32_t)hr);
        return (uint32_t)hr;
    }
    s.aliased = false;
    if (s.cap < size) {
        if (s.guest) gfree(s.guest);
        s.cap = size; s.guest = gmalloc(size ? size : 16);
    }
    s.size = size; s.host = mp.pData; s.type = type; s.mapped = true;
    // D3D11_MAP_READ, _WRITE and _READ_WRITE see the current contents; WRITE_DISCARD doesn't, and NO_OVERWRITE only
    // writes where the GPU isn't reading, so the staging copy (all the guest wrote before) is already right
    if (type <= D3D11_MAP_READ_WRITE && size) { memcpy(G2H(s.guest), mp.pData, size); g_stats.bytes_in += size; }
    if (out) { wr32(out, s.guest); wr32(out + 4, mp.RowPitch); wr32(out + 8, mp.DepthPitch); }
    trace(m, (uint32_t)hr);
    return (uint32_t)hr;
}
uint32_t sp_Unmap(CPU *c, ComObj *self, const ComMethod *m) {
    auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(reinterpret_cast<Wrap *>(self)->host);
    Wrap *rw = unwrap_w(M(1));
    if (!rw) return 0;
    uint32_t sub = M(2);
    auto it = rw->stages.find(sub);
    if (it != rw->stages.end() && it->second.mapped) {
        Stage &s = it->second;
        if (!s.aliased && s.type != D3D11_MAP_READ && s.size && s.host) { memcpy(s.host, G2H(s.guest), s.size); g_stats.bytes_out += s.size; }
        s.mapped = false; s.host = nullptr;
    }
    ctx->Unmap(reinterpret_cast<ID3D11Resource *>(rw->host), sub);
    static int stats = -1;
    if (stats < 0) stats = getenv("RT_D3D11_STATS") != NULL;
    if (stats && g_stats.maps % 200000 == 0)
        rt_log("[d3d11] windows: stale %llu, crossing %llu, new %llu", (unsigned long long)g_win_stale,
               (unsigned long long)g_win_cross, (unsigned long long)g_win_new);
    if (stats && g_stats.maps % 20000 == 0)
        rt_log("[d3d11] maps %llu (aliased %llu, remaps %llu, window hits %llu misses %llu), copied in %llu MB, out %llu MB",
               (unsigned long long)g_stats.maps, (unsigned long long)g_stats.aliased, (unsigned long long)g_stats.remaps,
               (unsigned long long)g_win_hits, (unsigned long long)g_win_misses,
               (unsigned long long)(g_stats.bytes_in >> 20), (unsigned long long)(g_stats.bytes_out >> 20));
    return 0;
}
uint64_t g_stats_maps() { return g_stats.maps; }
uint32_t g_window_mb() { return g_window_bytes >> 20; }
uint32_t sp_GetResourceMinLOD(CPU *c, ComObj *self, const ComMethod *m) {
    auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(reinterpret_cast<Wrap *>(self)->host);
    FPUSH(c, ctx->GetResourceMinLOD(reinterpret_cast<ID3D11Resource *>(unwrap(M(1)))));   // float results come back in st0
    return 0;
}

// ---- DXGI structs ----
// DXGI_SWAP_CHAIN_DESC in the guest: BufferDesc (28 bytes), SampleDesc (8), BufferUsage @36, BufferCount @40,
// OutputWindow @44, Windowed @48, SwapEffect @52, Flags @56 (60 bytes)
void scd_in(uint32_t g, DXGI_SWAP_CHAIN_DESC *h) {
    memcpy(&h->BufferDesc, G2H(g), 28); memcpy(&h->SampleDesc, G2H(g + 28), 8);
    h->BufferUsage = rd32(g + 36); h->BufferCount = rd32(g + 40); h->OutputWindow = (HWND)(uintptr_t)rd32(g + 44);
    h->Windowed = (BOOL)rd32(g + 48); h->SwapEffect = (DXGI_SWAP_EFFECT)rd32(g + 52); h->Flags = rd32(g + 56);
}
void scd_out(const DXGI_SWAP_CHAIN_DESC *h, uint32_t g) {
    memcpy(G2H(g), &h->BufferDesc, 28); memcpy(G2H(g + 28), &h->SampleDesc, 8);
    wr32(g + 36, h->BufferUsage); wr32(g + 40, h->BufferCount); wr32(g + 44, (uint32_t)(uintptr_t)h->OutputWindow);
    wr32(g + 48, (uint32_t)h->Windowed); wr32(g + 52, (uint32_t)h->SwapEffect); wr32(g + 56, h->Flags);
}
uint32_t sp_CreateSwapChain(CPU *c, ComObj *self, const ComMethod *m) {
    auto *f = reinterpret_cast<IDXGIFactory *>(reinterpret_cast<Wrap *>(self)->host);
    if (!M(2)) return (uint32_t)DXGI_ERROR_INVALID_CALL;
    DXGI_SWAP_CHAIN_DESC d = {};
    scd_in(M(2), &d);
    rt_log("[d3d11] CreateSwapChain %ux%u fmt %u buffers %u hwnd 0x%x windowed %d effect %u flags 0x%x",
           d.BufferDesc.Width, d.BufferDesc.Height, d.BufferDesc.Format, d.BufferCount, (unsigned)(uintptr_t)d.OutputWindow,
           d.Windowed, d.SwapEffect, d.Flags);
    IDXGISwapChain *sc = nullptr;
    HRESULT hr = f->CreateSwapChain(reinterpret_cast<IUnknown *>(unwrap(M(1))), &d, M(3) ? &sc : nullptr);
    if (M(3)) wr32(M(3), wrap(sc, K_IDXGISwapChain));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_SwapChainGetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    auto *s = reinterpret_cast<IDXGISwapChain *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_SWAP_CHAIN_DESC d = {};
    HRESULT hr = s->GetDesc(&d);
    if (SUCCEEDED(hr) && M(1)) scd_out(&d, M(1));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_GetWindowAssociation(CPU *c, ComObj *self, const ComMethod *m) {
    auto *f = reinterpret_cast<IDXGIFactory *>(reinterpret_cast<Wrap *>(self)->host);
    HWND h = nullptr;
    HRESULT hr = f->GetWindowAssociation(&h);
    if (M(1)) wr32(M(1), (uint32_t)(uintptr_t)h);
    return (uint32_t)hr;
}
// DXGI_ADAPTER_DESC(1) in the guest: Description (128 UTF-16 units; the host's WCHAR is 4 bytes), VendorId, DeviceId, SubSysId, Revision @256..268,
// three SIZE_T memory sizes @272, AdapterLuid @284, (Flags @292)
void wstr_out(const WCHAR *h, uint32_t g, int n) {
    for (int k = 0; k < n; k++) wr16(g + 2 * k, (uint16_t)(h[k] > 0xFFFF ? '?' : h[k]));
    wr16(g + 2 * (n - 1), 0);
}
uint32_t clamp_mem(SIZE_T v) { return v > 0x7FC00000u ? 0x7FC00000u : (uint32_t)v; }   // a 32-bit game reads them as signed
void adapter_desc_out(const DXGI_ADAPTER_DESC *h, uint32_t g) {
    wstr_out(h->Description, g, 128);
    wr32(g + 256, h->VendorId); wr32(g + 260, h->DeviceId); wr32(g + 264, h->SubSysId); wr32(g + 268, h->Revision);
    wr32(g + 272, clamp_mem(h->DedicatedVideoMemory)); wr32(g + 276, clamp_mem(h->DedicatedSystemMemory));
    wr32(g + 280, clamp_mem(h->SharedSystemMemory)); memcpy(G2H(g + 284), &h->AdapterLuid, 8);
}
uint32_t sp_AdapterGetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    auto *a = reinterpret_cast<IDXGIAdapter *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_ADAPTER_DESC d = {};
    HRESULT hr = a->GetDesc(&d);
    if (SUCCEEDED(hr) && M(1)) adapter_desc_out(&d, M(1));
    return fail_log(m, (uint32_t)hr);
}
uint32_t sp_AdapterGetDesc1(CPU *c, ComObj *self, const ComMethod *m) {
    auto *a = reinterpret_cast<IDXGIAdapter1 *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_ADAPTER_DESC1 d = {};
    HRESULT hr = a->GetDesc1(&d);
    if (SUCCEEDED(hr) && M(1)) {
        DXGI_ADAPTER_DESC d0 = {};
        memcpy(d0.Description, d.Description, sizeof d0.Description);
        d0.VendorId = d.VendorId; d0.DeviceId = d.DeviceId; d0.SubSysId = d.SubSysId; d0.Revision = d.Revision;
        d0.DedicatedVideoMemory = d.DedicatedVideoMemory; d0.DedicatedSystemMemory = d.DedicatedSystemMemory;
        d0.SharedSystemMemory = d.SharedSystemMemory; d0.AdapterLuid = d.AdapterLuid;
        adapter_desc_out(&d0, M(1)); wr32(M(1) + 292, d.Flags);
    }
    return fail_log(m, (uint32_t)hr);
}
// DXGI_OUTPUT_DESC in the guest: DeviceName (64 bytes), DesktopCoordinates (16), AttachedToDesktop @80, Rotation @84,
// Monitor @88
uint32_t sp_OutputGetDesc(CPU *c, ComObj *self, const ComMethod *m) {
    auto *o = reinterpret_cast<IDXGIOutput *>(reinterpret_cast<Wrap *>(self)->host);
    DXGI_OUTPUT_DESC d = {};
    HRESULT hr = o->GetDesc(&d);
    if (SUCCEEDED(hr) && M(1)) {
        uint32_t g = M(1);
        wstr_out(d.DeviceName, g, 32);
        memcpy(G2H(g + 64), &d.DesktopCoordinates, 16);
        wr32(g + 80, (uint32_t)d.AttachedToDesktop); wr32(g + 84, (uint32_t)d.Rotation);
        wr32(g + 88, 1);   // the one monitor (MonitorFromWindow's)
    }
    return fail_log(m, (uint32_t)hr);
}

#include "d3d11_methods.inc"

ComClass *class_ptr(int k) { return &k_classes[k]; }
int resolve_class(void *host, int k) {
    if (k != K_ID3D11Resource) return k;
    D3D11_RESOURCE_DIMENSION dim;
    static_cast<ID3D11Resource *>(host)->GetType(&dim);
    switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: return K_ID3D11Buffer;
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: return K_ID3D11Texture1D;
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: return K_ID3D11Texture2D;
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: return K_ID3D11Texture3D;
    default: return k;
    }
}

// ---------------- backend loading and the host WSI ----------------
}   // namespace
extern "C" {
int rt_cocoa_refresh_hz(void);
int rt_cocoa_set_fullscreen(uint32_t hwnd, int on);
void *rt_window_layer(uint32_t hwnd);
void rt_window_size(uint32_t hwnd, int *w, int *h);
void rt_cocoa_screen_size(int *w, int *h);
extern char rt_exe_dir[1024];
}
namespace {
void wsi_size(void *hwnd, uint32_t *w, uint32_t *h) { int a = 0, b = 0; rt_window_size((uint32_t)(uintptr_t)hwnd, &a, &b); *w = (uint32_t)a; *h = (uint32_t)b; }
void *wsi_layer(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd); }
int wsi_is_window(void *hwnd) { return rt_window_layer((uint32_t)(uintptr_t)hwnd) != nullptr; }
int wsi_fullscreen(void *hwnd, int on) { return rt_cocoa_set_fullscreen((uint32_t)(uintptr_t)hwnd, on); }
void wsi_display(uint32_t *w, uint32_t *h, uint32_t *mhz) { int a, b; rt_cocoa_screen_size(&a, &b); *w = (uint32_t)a; *h = (uint32_t)b; *mhz = (uint32_t)rt_cocoa_refresh_hz() * 1000; }

bool readable(const std::string &p) { return access(p.c_str(), R_OK) == 0; }

// the Vulkan driver: KosmicKrisp from `make kosmickrisp` (see d3d9_bridge.cpp)
void setup_vulkan() {
    std::string exe = rt_exe_dir;
    bool user_icd = getenv("VK_DRIVER_FILES") || getenv("VK_ICD_FILENAMES");
    struct { std::string icd, loader; } layouts[] = {
        { exe + "/kosmickrisp/kosmickrisp_icd.json", exe + "/kosmickrisp/libvulkan.1.dylib" },
        { exe + "/../Resources/kosmickrisp/kosmickrisp_icd.json", exe + "/../Frameworks/kosmickrisp/libvulkan.1.dylib" },
    };
    for (auto &l : layouts) {
        if (!readable(l.icd)) continue;
        if (!user_icd) setenv("VK_DRIVER_FILES", l.icd.c_str(), 1);
        if (readable(l.loader)) setenv("DXVK_VULKAN_LOADER", l.loader.c_str(), 0);
        rt_log("[d3d11] Vulkan driver: %s", user_icd ? "(set by the user)" : l.icd.c_str());
        return;
    }
    if (!user_icd) rt_log("[d3d11] no bundled KosmicKrisp (make kosmickrisp); using the system's Vulkan drivers");
}

typedef HRESULT (WINAPI *PFN_CreateFactory)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT, UINT,
                                           ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
PFN_CreateFactory g_factory1, g_factory;
PFN_CreateDevice g_device;

bool load_backend() {
    static int done = 0;
    if (done) return g_device && g_factory1;
    done = 1;
    setup_vulkan();
    std::string logs = std::string(rt_data_dir) + "/dxvk";   // DXVK's logs and caches: the app's data folder
    mkdir(logs.c_str(), 0755);
    setenv("DXVK_LOG_PATH", logs.c_str(), 0);
    setenv("DXVK_SHADER_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_STATE_CACHE_PATH", logs.c_str(), 0);
    setenv("DXVK_FRAME_RATE", "0", 0);   // CAMetalLayer's vsync paces the frames
    // Frame pacing on the display's held rates: presents no sooner than midway between the target's frame time and
    // the next faster rate the panel can hold (KosmicKrisp's MESA_KK_PRESENT_MIN_INTERVAL). A 120 Hz ProMotion panel
    // holds 240/n Hz, so 60 -> 80 is the next one and the interval is 14.6 ms. RT_TARGET_FPS (default 60, 0: off)
    // or MESA_KK_PRESENT_MIN_INTERVAL itself override it.
    {
        const char *t = getenv("RT_TARGET_FPS");
        int target = t ? atoi(t) : 60, hz = rt_cocoa_refresh_hz();
        if (target > 0 && hz > target && hz % target == 0) {
            double next = hz == 120 ? 240.0 / (240 / target - 1) : (double)hz / (hz / target - 1);
            char v[32]; snprintf(v, sizeof v, "%.5f", (1.0 / target + 1.0 / next) / 2);
            if (!getenv("MESA_KK_PRESENT_MIN_INTERVAL")) {
                setenv("MESA_KK_PRESENT_MIN_INTERVAL", v, 1);
                rt_log("[d3d11] frame pacing: %d fps on a %d Hz display, presents at least %s s apart", target, hz, v);
            }
        }
        // the game's own vsync switch off (Present with sync interval 0) would run past the target: every present
        // waits for the display, so the pacing above holds whatever the game's options say
        if (target > 0 && hz >= target && hz % target == 0 && !getenv("DXVK_CONFIG")) setenv("DXVK_CONFIG", "dxgi.syncInterval = 1", 1);
    }
    // the configuration is ours too: the working directory is the game's, which may hold a dxvk.conf for Wine
    setenv("DXVK_CONFIG_FILE", (logs + "/dxvk.conf").c_str(), 0);
    const char *dir = getenv("RT_DXVK_DIR");
    std::vector<std::string> tries;
    if (dir) tries.push_back(dir);
    tries.push_back(std::string(rt_exe_dir) + "/../Frameworks");
    tries.push_back(std::string(rt_exe_dir) + "/dxvk");
    void *dxgi = nullptr, *d3d11 = nullptr;
    for (auto &t : tries) {
        if (!(dxgi = dlopen((t + "/libdxvk_dxgi.dylib").c_str(), RTLD_NOW | RTLD_LOCAL))) continue;
        d3d11 = dlopen((t + "/libdxvk_d3d11.dylib").c_str(), RTLD_NOW | RTLD_LOCAL);
        rt_log("[d3d11] backend: %s", t.c_str());
        break;
    }
    if (!dxgi || !d3d11) { rt_log("[d3d11] no DXVK d3d11/dxgi found (set RT_DXVK_DIR): %s", dlerror()); return false; }
    static DxvkHostWsiCallbacks cb = {};
    cb.version = 1; cb.get_window_size = wsi_size; cb.get_metal_layer = wsi_layer; cb.is_window = wsi_is_window;
    cb.get_display = wsi_display; cb.set_fullscreen = wsi_fullscreen;
    for (void *lib : {dxgi, d3d11})
        if (auto setcb = reinterpret_cast<void (*)(const DxvkHostWsiCallbacks *)>(dlsym(lib, "dxvk_host_wsi_set_callbacks"))) setcb(&cb);
    setenv("DXVK_WSI_DRIVER", "Host", 0);
    g_factory1 = reinterpret_cast<PFN_CreateFactory>(dlsym(dxgi, "CreateDXGIFactory1"));
    g_factory = reinterpret_cast<PFN_CreateFactory>(dlsym(dxgi, "CreateDXGIFactory"));
    g_device = reinterpret_cast<PFN_CreateDevice>(dlsym(d3d11, "D3D11CreateDevice"));
    return g_device && g_factory1;
}

uint32_t create_factory(PFN_CreateFactory *fn, uint32_t riid, uint32_t out) {
    if (!out) return (uint32_t)E_POINTER;
    wr32(out, 0);
    if (!load_backend() || !*fn) return (uint32_t)E_FAIL;
    IID iid; memcpy(&iid, G2H(riid), sizeof iid);
    int k = class_for_iid(iid);
    if (k < 0) return (uint32_t)E_NOINTERFACE;
    void *f = nullptr;
    HRESULT hr = (*fn)(iid, &f);
    if (SUCCEEDED(hr)) wr32(out, wrap(f, k));
    rt_log("[d3d11] CreateDXGIFactory -> 0x%x", (unsigned)hr);
    return (uint32_t)hr;
}
// D3D11CreateDevice's arguments from guest stack slot `a` (pAdapter .. SDKVersion), then the outs
uint32_t create_device(CPU *c, int a, uint32_t ppdev, uint32_t pfl, uint32_t pctx) {
    if (!load_backend()) return (uint32_t)E_FAIL;
    ID3D11Device *dev = nullptr; ID3D11DeviceContext *ctx = nullptr; D3D_FEATURE_LEVEL fl = {};
    HRESULT hr = g_device((IDXGIAdapter *)unwrap(ARG(a)), (D3D_DRIVER_TYPE)ARG(a + 1), nullptr, ARG(a + 3),
                          (const D3D_FEATURE_LEVEL *)gp(ARG(a + 4)), ARG(a + 5), ARG(a + 6),
                          ppdev ? &dev : nullptr, pfl ? &fl : nullptr, pctx ? &ctx : nullptr);
    if (ppdev) wr32(ppdev, wrap(dev, K_ID3D11Device));
    if (pctx) wr32(pctx, wrap(ctx, K_ID3D11DeviceContext));
    if (pfl) wr32(pfl, (uint32_t)fl);
    rt_log("[d3d11] D3D11CreateDevice(driver %u, flags 0x%x, %u levels) -> 0x%x, level 0x%x", ARG(a + 1), ARG(a + 3), ARG(a + 5),
           (unsigned)hr, (unsigned)fl);
    return (uint32_t)hr;
}

}   // namespace


extern "C" {
SHIM(dxgi_CreateDXGIFactory, 2) { return create_factory(&g_factory, ARG(0), ARG(1)); }
SHIM(dxgi_CreateDXGIFactory1, 2) { return create_factory(&g_factory1, ARG(0), ARG(1)); }
SHIM(dxgi_CreateDXGIFactory2, 3) { return create_factory(&g_factory1, ARG(1), ARG(2)); }
// D3D11CreateDevice(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice,
// pFeatureLevel, ppImmediateContext)
SHIM(d3d11_D3D11CreateDevice, 10) { return create_device(c, 0, ARG(7), ARG(8), ARG(9)); }
// D3D11CreateDeviceAndSwapChain(the same seven, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppContext)
SHIM(d3d11_D3D11CreateDeviceAndSwapChain, 12) {
    uint32_t pdesc = ARG(7), ppsc = ARG(8), ppdev = ARG(9);
    if (ppsc) wr32(ppsc, 0);
    uint32_t hr = create_device(c, 0, ppdev, ARG(10), ARG(11));
    if ((int32_t)hr < 0 || !pdesc || !ppsc) return hr;
    // the swap chain through the device's factory, as the real function does
    Wrap *dw = unwrap_w(rd32(ppdev));
    IDXGIDevice *xd = nullptr; IDXGIAdapter *ad = nullptr; IDXGIFactory *f = nullptr;
    DXGI_SWAP_CHAIN_DESC d = {};
    scd_in(pdesc, &d);
    HRESULT r = dw->host->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd);
    if (SUCCEEDED(r)) r = xd->GetAdapter(&ad);
    if (SUCCEEDED(r)) r = ad->GetParent(__uuidof(IDXGIFactory), (void **)&f);
    IDXGISwapChain *sc = nullptr;
    if (SUCCEEDED(r)) r = f->CreateSwapChain(dw->host, &d, &sc);
    if (f) f->Release();
    if (ad) ad->Release();
    if (xd) xd->Release();
    if (SUCCEEDED(r)) wr32(ppsc, wrap(sc, K_IDXGISwapChain));
    rt_log("[d3d11] D3D11CreateDeviceAndSwapChain: swap chain -> 0x%x", (unsigned)r);
    return (uint32_t)r;
}
}
