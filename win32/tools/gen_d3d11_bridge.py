#!/usr/bin/env python3
"""Method tables for the Direct3D 11 / DXGI bridge (runtime/d3d11_bridge.cpp), read from the C vtables of the
MinGW DirectX headers DXVK ships (include/native/directx/{d3d11,dxgi}.h).

Every method becomes one ComMethod: a signature string with one token per guest stack argument, run by the bridge's
generic forwarder, or a hand-written function (SPECIAL below) where a struct's layout differs between 32 and 64 bits
or an argument needs more than a pointer translation.

Signature tokens (the bridge's forward() reads them):
  u  32-bit value              i  signed 32-bit value          f  float (passed in a float register)
  p  pointer to data           g  REFIID / REFGUID (a pointer, remembered for Q)
  W  HWND                      n  ignored pointer, passed as NULL      z  count passed as 0
  I  interface in              A  array of interfaces in (count: the last u before it)
  O<k>  interface out          Z<k>  array of interfaces out (count: the last u before it)
  Q  void** interface out, class from the last g
  v  (first, takes no argument) the method returns void
<k> is a class number encoded as chr(0x30 + n).

usage: gen_d3d11_bridge.py HEADER_DIR OUT.inc
"""
import re
import sys

# interfaces the bridge wraps (in the order of the class enum); abstract bases are wrapped when a method declares
# them (ID3D11Resource is resolved to the real resource type at run time)
WRAPPED = [
    "IUnknown",
    "IDXGIFactory1", "IDXGIAdapter1", "IDXGIOutput", "IDXGISwapChain", "IDXGIDevice1", "IDXGISurface1",
    "IDXGIResource",
    "ID3D11Device", "ID3D11DeviceContext", "ID3D11Resource",
    "ID3D11Buffer", "ID3D11Texture1D", "ID3D11Texture2D", "ID3D11Texture3D",
    "ID3D11ShaderResourceView", "ID3D11RenderTargetView", "ID3D11DepthStencilView", "ID3D11UnorderedAccessView",
    "ID3D11VertexShader", "ID3D11PixelShader", "ID3D11GeometryShader", "ID3D11HullShader", "ID3D11DomainShader",
    "ID3D11ComputeShader", "ID3D11InputLayout", "ID3D11BlendState", "ID3D11DepthStencilState",
    "ID3D11RasterizerState", "ID3D11SamplerState", "ID3D11Query", "ID3D11Predicate", "ID3D11Counter",
    "ID3D11ClassLinkage", "ID3D11ClassInstance", "ID3D11CommandList",
]
# a declared type -> the class its objects are wrapped as (the most derived interface DXVK implements that the
# guest may use through it)
ALIAS = {
    "IDXGIFactory": "IDXGIFactory1", "IDXGIAdapter": "IDXGIAdapter1", "IDXGIDevice": "IDXGIDevice1",
    "IDXGISurface": "IDXGISurface1", "IDXGIObject": "IUnknown", "IDXGIDeviceSubObject": "IUnknown",
    "ID3D11DeviceChild": "IUnknown", "ID3D11Asynchronous": "ID3D11Query", "ID3D11View": "IUnknown",
}
# IIDs a QueryInterface may ask for, and the class of what comes back
IIDS = {
    "IUnknown": "IUnknown",
    "IDXGIObject": "IUnknown", "IDXGIFactory": "IDXGIFactory1", "IDXGIFactory1": "IDXGIFactory1",
    "IDXGIAdapter": "IDXGIAdapter1", "IDXGIAdapter1": "IDXGIAdapter1", "IDXGIOutput": "IDXGIOutput",
    "IDXGISwapChain": "IDXGISwapChain", "IDXGIDevice": "IDXGIDevice1", "IDXGIDevice1": "IDXGIDevice1",
    "IDXGISurface": "IDXGISurface1", "IDXGISurface1": "IDXGISurface1", "IDXGIResource": "IDXGIResource",
    "ID3D11Device": "ID3D11Device", "ID3D11DeviceContext": "ID3D11DeviceContext",
    "ID3D11Resource": "ID3D11Resource", "ID3D11Buffer": "ID3D11Buffer", "ID3D11Texture1D": "ID3D11Texture1D",
    "ID3D11Texture2D": "ID3D11Texture2D", "ID3D11Texture3D": "ID3D11Texture3D",
}
# hand-written methods: "Method" (in every interface) or "Interface::Method" -> function in d3d11_bridge.cpp
SPECIAL = {
    "QueryInterface": "sp_QueryInterface", "AddRef": "sp_AddRef", "Release": "sp_Release",
    "ID3D11Device::CreateBuffer": "sp_CreateBuffer",
    "ID3D11Device::CreateTexture1D": "sp_CreateTexture1D",
    "ID3D11Device::CreateTexture2D": "sp_CreateTexture2D",
    "ID3D11Device::CreateTexture3D": "sp_CreateTexture3D",
    "ID3D11Device::CreateInputLayout": "sp_CreateInputLayout",
    "ID3D11Device::CreateGeometryShaderWithStreamOutput": "sp_CreateGSWithSO",
    "ID3D11DeviceContext::Map": "sp_Map",
    "ID3D11DeviceContext::Unmap": "sp_Unmap",
    "ID3D11DeviceContext::GetResourceMinLOD": "sp_GetResourceMinLOD",
    "IDXGIFactory1::CreateSwapChain": "sp_CreateSwapChain",
    "IDXGIFactory1::GetWindowAssociation": "sp_GetWindowAssociation",
    "IDXGIAdapter1::GetDesc": "sp_AdapterGetDesc",
    "IDXGIAdapter1::GetDesc1": "sp_AdapterGetDesc1",
    "IDXGIOutput::GetDesc": "sp_OutputGetDesc",
    "IDXGISwapChain::GetDesc": "sp_SwapChainGetDesc",
    "IDXGISurface1::Map": "sp_Unsupported", "IDXGISurface1::GetDC": "sp_Unsupported",
    "IDXGIResource::GetSharedHandle": "sp_Unsupported",
    "IDXGIDevice1::CreateSurface": "sp_Unsupported", "IDXGIDevice1::QueryResourceResidency": "sp_Unsupported",
}
INTS = {"UINT", "INT", "BOOL", "WINBOOL", "UINT8", "SIZE_T", "HANDLE", "HMODULE", "DWORD", "ULONG", "UINT64"}

def parse(text):
    out = {}
    for m in re.finditer(r"typedef struct (\w+)Vtbl \{(.*?)\} \1Vtbl;", text, re.S):
        name, body = m.group(1), m.group(2)
        meths = []
        for mm in re.finditer(r"(\w[\w\s\*]*?)\s*\(STDMETHODCALLTYPE \*(\w+)\)\((.*?)\);", body, re.S):
            ret, mname, params = mm.group(1).strip(), mm.group(2), mm.group(3)
            ps = [" ".join(p.split()) for p in params.split(",")][1:]   # drop This
            meths.append((ret, mname, ps))
        out[name] = meths
    return out

def cls_of(t):
    t = ALIAS.get(t, t)
    if t not in WRAPPED: sys.exit("no class for %s" % t)
    return WRAPPED.index(t)

def token(p, prev_names):
    pname = p.split()[-1].lstrip("*")
    if pname == "ppClassInstances": return "n"
    if pname == "NumClassInstances": return "z"
    raw = p
    if "[" in p: return "p"   # const FLOAT ColorRGBA[4]: an array argument is a pointer
    t = re.sub(r"\bconst\b", "", p).replace("*", " * ").split()[:-1]
    stars = t.count("*")
    base = [x for x in t if x != "*"][0]
    if stars == 0:
        if base in ("REFIID", "REFGUID"): return "g"
        if base == "FLOAT": return "f"
        if base == "HWND": return "W"
        if base == "INT": return "i"
        if base in ("LPSTR", "LPCSTR", "LPWSTR", "LPCWSTR", "HDC"): return "p"   # pointer typedefs
        if base in INTS or base.startswith(("D3D", "DXGI")): return "u"
        sys.exit("unknown by-value type %s in %r" % (base, p))
    iface = base.startswith("I") and base[1:2].isupper() and (base in WRAPPED or base in ALIAS)
    if stars == 1:
        return "I" if iface else "p"
    if stars == 2:
        if base == "void": return "Q"
        if not iface: return "p"
        if "*const *" in raw.replace(" ", "").replace("*const*", "*const *"): return "A"
        if prev_names and prev_names[-1].startswith("Num"): return "Z" + chr(0x30 + cls_of(base))
        return "O" + chr(0x30 + cls_of(base))
    sys.exit("unhandled %r" % p)

def main():
    hdr, out = sys.argv[1], sys.argv[2]
    vt = {}
    for f in ("dxgi.h", "d3d11.h"):
        vt.update(parse(open("%s/%s" % (hdr, f)).read()))
    vt["IUnknown"] = vt["IDXGIObject"][:3]
    # included twice by the bridge: with D3D11_BRIDGE_ENUMS for the class numbers, then for the tables
    lines = ["// made by win32/tools/gen_d3d11_bridge.py from DXVK's include/native/directx headers: do not edit",
             "#ifdef D3D11_BRIDGE_ENUMS", "enum {"] + ["    K_%s = %d," % (n, i) for i, n in enumerate(WRAPPED)] + ["    K_COUNT", "};"]
    lines.append("static int class_for_iid(REFIID iid) {")
    for iid, k in IIDS.items():
        lines.append("    if (iid == __uuidof(%s)) return K_%s;" % (iid, k))
    lines.append("    return -1;")
    lines.append("}")
    lines.append("#else")
    for name in WRAPPED:
        meths = vt[name]
        lines.append("static const ComMethod mt_%s[] = {" % name)
        for idx, (ret, mname, ps) in enumerate(meths):
            sp = SPECIAL.get("%s::%s" % (name, mname)) or SPECIAL.get(mname)
            if sp:
                lines.append('    {"%s", %d, %s, 0, "", %d},' % (mname, 1 + len(ps), sp, idx))
                continue
            sig, names = ("v" if ret == "void" else ""), []   # v: no result (the forwarder doesn't read x0)
            for p in ps:
                sig += token(p, names)
                names.append(p.split()[-1].lstrip("*"))
            nints = 1 + sum(1 for c in sig if c in "uipgWnzIAOZQ")
            if nints > 8:
                # Apple's arm64 ABI packs 4-byte stack arguments; the forwarder passes 8-byte slots, so every
                # argument past the eighth must be pointer-sized
                if any(c in "uiz" for c in [c for c in sig if c in "uipgWnzIAOZQ"][7:]):
                    sys.exit("%s::%s: 4-byte stack argument past the eighth: %s" % (name, mname, sig))
            if ret == "FLOAT": sys.exit("%s::%s returns a float: write it out (SPECIAL)" % (name, mname))
            fl = "forward"
            esc = "".join(c if 0x20 <= ord(c) < 0x7f and c not in '"\\' else "\\x%02x\" \"" % ord(c) for c in sig)
            lines.append('    {"%s", %d, %s, 0, "%s", %d},' % (mname, 1 + len(ps), fl, esc, idx))
        lines.append("};")
    lines.append("static ComClass k_classes[K_COUNT] = {")
    for name in WRAPPED:
        lines.append('    {"%s", (int)(sizeof mt_%s / sizeof mt_%s[0]), mt_%s, 0, nullptr},' % (name, name, name, name))
    lines.append("};")
    lines.append("#endif")
    open(out, "w").write("\n".join(lines) + "\n")
    print("%s: %d classes, %d methods" % (out, len(WRAPPED), sum(len(vt[n]) for n in WRAPPED)))

if __name__ == "__main__":
    main()
