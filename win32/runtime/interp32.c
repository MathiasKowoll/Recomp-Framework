// An i386 interpreter for guest code made at run time, which no translation exists for: the trampolines and stubs
// a runtime such as Mono writes into memory (rt_dynamic_call routes calls and jumps to addresses outside every
// image here). It covers the instructions such generators emit (integer, a few x87 and SSE moves), and leaves to
// the translated code everything else: a call or jump into an image runs the translated function.
//
// Each guest call into generated code is one interp_run (one guest frame): it returns when that frame does its
// `ret` to the caller's return address. A `ret` that pops some other address is a jump (code that pushes its target
// and returns), a jump to code in an image is a tail call.
#include "rt32.h"

extern int (*rt_dynamic_call)(CPU *c, uint32_t target);
uint32_t rt_module_of(uint32_t a);

typedef struct {
    CPU *c;
    uint32_t eip, start;
    uint32_t cf, zf, sf, of, pf;   // flags after the last flag-setting instruction
    int op16, seg_fs, rep, repne;
} I;

static uint32_t *reg32(CPU *c, int r) {
    switch (r) {
    case 0: return &c->eax; case 1: return &c->ecx; case 2: return &c->edx; case 3: return &c->ebx;
    case 4: return &c->esp; case 5: return &c->ebp; case 6: return &c->esi; default: return &c->edi;
    }
}
static uint32_t get_reg(I *s, int r, int size) {
    if (size == 4) return *reg32(s->c, r);
    if (size == 2) return *reg32(s->c, r) & 0xFFFF;
    return r < 4 ? (*reg32(s->c, r) & 0xFF) : ((*reg32(s->c, r - 4) >> 8) & 0xFF);
}
static void set_reg(I *s, int r, int size, uint32_t v) {
    if (size == 4) *reg32(s->c, r) = v;
    else if (size == 2) *reg32(s->c, r) = (*reg32(s->c, r) & 0xFFFF0000u) | (v & 0xFFFF);
    else if (r < 4) *reg32(s->c, r) = (*reg32(s->c, r) & ~0xFFu) | (v & 0xFF);
    else *reg32(s->c, r - 4) = (*reg32(s->c, r - 4) & ~0xFF00u) | ((v & 0xFF) << 8);
}

static uint8_t fetch8(I *s) { return rd8(s->eip++); }
static uint16_t fetch16(I *s) { uint16_t v = rd16(s->eip); s->eip += 2; return v; }
static uint32_t fetch32(I *s) { uint32_t v = rd32(s->eip); s->eip += 4; return v; }

// ModRM operand: a register (is_reg) or a guest address
typedef struct { int is_reg, reg; uint32_t addr; } Op;
static Op modrm(I *s, uint8_t m, int *regf) {
    Op o = {0, 0, 0};
    int mod = m >> 6, rm = m & 7;
    *regf = (m >> 3) & 7;
    if (mod == 3) { o.is_reg = 1; o.reg = rm; return o; }
    uint32_t a = 0;
    if (rm == 4) {
        uint8_t sib = fetch8(s);
        int scale = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
        if (base == 5 && mod == 0) a = fetch32(s); else a = *reg32(s->c, base);
        if (idx != 4) a += *reg32(s->c, idx) << scale;
    } else if (rm == 5 && mod == 0) a = fetch32(s);
    else a = *reg32(s->c, rm);
    if (mod == 1) a += (uint32_t)(int32_t)(int8_t)fetch8(s);
    else if (mod == 2) a += fetch32(s);
    if (s->seg_fs) a += s->c->fsbase;
    o.addr = a;
    return o;
}
static uint32_t rd_op(I *s, Op o, int size) {
    if (o.is_reg) return get_reg(s, o.reg, size);
    return size == 4 ? rd32(o.addr) : size == 2 ? rd16(o.addr) : rd8(o.addr);
}
static void wr_op(I *s, Op o, int size, uint32_t v) {
    if (o.is_reg) { set_reg(s, o.reg, size, v); return; }
    if (size == 4) wr32(o.addr, v); else if (size == 2) wr16(o.addr, (uint16_t)v); else wr8(o.addr, (uint8_t)v);
}

static uint32_t mask(int size) { return size == 4 ? 0xFFFFFFFFu : size == 2 ? 0xFFFFu : 0xFFu; }
static uint32_t sbit(int size) { return size == 4 ? 0x80000000u : size == 2 ? 0x8000u : 0x80u; }
static void logic_flags(I *s, uint32_t r, int size) {
    r &= mask(size); s->cf = 0; s->of = 0; s->zf = r == 0; s->sf = (r & sbit(size)) != 0; s->pf = r;
}
// the eight ALU operations of opcodes 00-3F / 80-83: add or adc sbb and sub xor cmp
static uint32_t alu(I *s, int op, uint32_t a, uint32_t b, int size) {
    uint32_t m = mask(size), sb = sbit(size), r;
    a &= m; b &= m;
    switch (op) {
    case 0: r = (a + b) & m; s->cf = r < a; s->of = ((~(a ^ b) & (a ^ r)) & sb) != 0; break;
    case 2: { uint32_t ci = s->cf; r = (a + b + ci) & m; s->cf = ci ? r <= a : r < a; s->of = ((~(a ^ b) & (a ^ r)) & sb) != 0; break; }
    case 3: { uint32_t ci = s->cf; r = (a - b - ci) & m; s->cf = ci ? a <= b : a < b; s->of = (((a ^ b) & (a ^ r)) & sb) != 0; break; }
    case 5: case 7: r = (a - b) & m; s->cf = a < b; s->of = (((a ^ b) & (a ^ r)) & sb) != 0; break;
    case 1: r = a | b; logic_flags(s, r, size); return r;
    case 4: r = a & b; logic_flags(s, r, size); return r;
    default: r = a ^ b; logic_flags(s, r, size); return r;   // 6: xor
    }
    s->zf = r == 0; s->sf = (r & sb) != 0; s->pf = r;
    return r;
}
static int cond(I *s, int cc) {
    int pf = !__builtin_parity(s->pf & 0xFF);
    int r;
    switch (cc >> 1) {
    case 0: r = s->of; break;
    case 1: r = s->cf; break;
    case 2: r = s->zf; break;
    case 3: r = s->cf || s->zf; break;
    case 4: r = s->sf; break;
    case 5: r = pf; break;
    case 6: r = s->sf != s->of; break;
    default: r = s->zf || (s->sf != s->of); break;
    }
    return (cc & 1) ? !r : r;
}
static uint32_t shift(I *s, int op, uint32_t v, uint32_t n, int size) {
    uint32_t m = mask(size), bits = (uint32_t)size * 8;
    n &= 31; v &= m;
    if (!n) return v;
    uint32_t r;
    switch (op) {
    case 0: r = ((v << (n % bits)) | (v >> ((bits - n % bits) % bits))) & m; s->cf = r & 1; break;   // rol
    case 1: r = ((v >> (n % bits)) | (v << ((bits - n % bits) % bits))) & m; s->cf = (r & sbit(size)) != 0; break;   // ror
    case 4: case 6: s->cf = n <= bits ? (v >> (bits - n)) & 1 : 0; r = n < bits ? (v << n) & m : 0; s->of = ((r & sbit(size)) != 0) ^ s->cf; break;
    case 5: s->cf = (v >> (n - 1)) & 1; r = n < bits ? v >> n : 0; s->of = (v & sbit(size)) != 0; break;
    case 7: { int32_t sv = size == 4 ? (int32_t)v : size == 2 ? (int16_t)v : (int8_t)v; s->cf = (sv >> (n - 1)) & 1; r = (uint32_t)(sv >> (n < bits ? n : bits - 1)) & m; s->of = 0; break; }
    default: rt_fatal("[interp] rcl/rcr at 0x%x", s->eip);
    }
    if (op >= 4) { s->zf = r == 0; s->sf = (r & sbit(size)) != 0; s->pf = r; }
    return r;
}

static void push(CPU *c, uint32_t v) { c->esp -= 4; wr32(c->esp, v); }
static uint32_t pop(CPU *c) { uint32_t v = rd32(c->esp); c->esp += 4; return v; }

static int is_dynamic(uint32_t a);
static void bad(I *s, uint32_t at, const char *what) {
    uint8_t b[12]; for (int i = 0; i < 12; i++) b[i] = rd8(at + (uint32_t)i);
    rt_fatal("[interp] %s at 0x%x (code made at run time, entered at 0x%x): %02x %02x %02x %02x %02x %02x %02x %02x",
             what, at, s->start, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
}

// run generated code from `start` until its frame returns. Returns once the guest has done the `ret` (or a tail
// call into an image has).
static void interp_run(CPU *c, uint32_t start) {
    I st = {0}; I *s = &st;
    s->c = c; s->eip = s->start = start;
    uint32_t entry_esp = c->esp, entry_ret = rd32(c->esp);
    for (;;) {
        uint32_t at = s->eip;
        s->op16 = 0; s->seg_fs = 0; s->rep = 0; s->repne = 0;
        uint8_t op;
        for (;;) {   // prefixes
            op = fetch8(s);
            if (op == 0x66) s->op16 = 1;
            else if (op == 0x64) s->seg_fs = 1;
            else if (op == 0xF3) s->rep = 1;
            else if (op == 0xF2) s->repne = 1;
            else if (op == 0xF0 || op == 0x2E || op == 0x3E || op == 0x26 || op == 0x36) continue;
            else if (op == 0x65) bad(s, at, "gs: prefix");
            else break;
        }
        int osz = s->op16 ? 2 : 4, regf;
        if (op < 0x40 && (op & 7) < 6) {   // ALU r/m, reg / reg, r/m / acc, imm
            int aop = op >> 3, form = op & 7, size = (form & 1) ? osz : 1;
            if (form < 4) {
                Op o = modrm(s, fetch8(s), &regf);
                uint32_t a = form < 2 ? rd_op(s, o, size) : get_reg(s, regf, size), b = form < 2 ? get_reg(s, regf, size) : rd_op(s, o, size);
                uint32_t r = alu(s, aop, a, b, size);
                if (aop != 7) { if (form < 2) wr_op(s, o, size, r); else set_reg(s, regf, size, r); }
            } else {
                uint32_t imm = size == 1 ? fetch8(s) : size == 2 ? fetch16(s) : fetch32(s);
                uint32_t r = alu(s, aop, get_reg(s, 0, size), imm, size);
                if (aop != 7) set_reg(s, 0, size, r);
            }
            continue;
        }
        switch (op) {
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {   // inc / dec r32
            uint32_t cf = s->cf, *r = reg32(c, op & 7);
            *r = alu(s, op < 0x48 ? 0 : 5, *r, 1, 4); s->cf = cf; break;
        }
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
            push(c, *reg32(c, op & 7)); break;
        case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
            uint32_t v = pop(c); *reg32(c, op & 7) = v; break;
        }
        case 0x60: { uint32_t sp = c->esp; push(c, c->eax); push(c, c->ecx); push(c, c->edx); push(c, c->ebx); push(c, sp); push(c, c->ebp); push(c, c->esi); push(c, c->edi); break; }   // pushad
        case 0x61: c->edi = pop(c); c->esi = pop(c); c->ebp = pop(c); pop(c); c->ebx = pop(c); c->edx = pop(c); c->ecx = pop(c); c->eax = pop(c); break;   // popad
        case 0x68: push(c, fetch32(s)); break;
        case 0x6A: push(c, (uint32_t)(int32_t)(int8_t)fetch8(s)); break;
        case 0x69: case 0x6B: {
            Op o = modrm(s, fetch8(s), &regf);
            int32_t a = (int32_t)rd_op(s, o, 4), b = op == 0x69 ? (int32_t)fetch32(s) : (int8_t)fetch8(s);
            int64_t r = (int64_t)a * b; set_reg(s, regf, 4, (uint32_t)r);
            s->cf = s->of = r != (int32_t)r; break;
        }
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
        case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
            int8_t d = (int8_t)fetch8(s); if (cond(s, op & 15)) s->eip += (uint32_t)(int32_t)d; break;
        }
        case 0x80: case 0x81: case 0x83: {
            int size = op == 0x80 ? 1 : osz;
            Op o = modrm(s, fetch8(s), &regf);
            uint32_t imm = op == 0x81 ? (size == 2 ? fetch16(s) : fetch32(s)) : (uint32_t)(int32_t)(int8_t)fetch8(s);
            uint32_t r = alu(s, regf, rd_op(s, o, size), imm, size);
            if (regf != 7) wr_op(s, o, size, r);
            break;
        }
        case 0x84: case 0x85: { int size = op == 0x84 ? 1 : osz; Op o = modrm(s, fetch8(s), &regf); logic_flags(s, rd_op(s, o, size) & get_reg(s, regf, size), size); break; }
        case 0x86: case 0x87: { int size = op == 0x86 ? 1 : osz; Op o = modrm(s, fetch8(s), &regf); uint32_t a = rd_op(s, o, size); wr_op(s, o, size, get_reg(s, regf, size)); set_reg(s, regf, size, a); break; }
        case 0x88: case 0x89: { int size = op == 0x88 ? 1 : osz; Op o = modrm(s, fetch8(s), &regf); wr_op(s, o, size, get_reg(s, regf, size)); break; }
        case 0x8A: case 0x8B: { int size = op == 0x8A ? 1 : osz; Op o = modrm(s, fetch8(s), &regf); set_reg(s, regf, size, rd_op(s, o, size)); break; }
        case 0x8D: { Op o = modrm(s, fetch8(s), &regf); set_reg(s, regf, 4, o.addr - (s->seg_fs ? c->fsbase : 0)); break; }
        case 0x8F: { Op o = modrm(s, fetch8(s), &regf); uint32_t v = pop(c); wr_op(s, o, 4, v); break; }
        case 0x90: break;
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: { uint32_t t = c->eax; c->eax = *reg32(c, op & 7); *reg32(c, op & 7) = t; break; }
        case 0x98: c->eax = s->op16 ? (c->eax & 0xFFFF0000u) | (uint16_t)(int16_t)(int8_t)c->eax : (uint32_t)(int32_t)(int16_t)c->eax; break;
        case 0x99: c->edx = (c->eax & 0x80000000u) ? 0xFFFFFFFFu : 0; break;
        case 0xA1: { uint32_t a = fetch32(s) + (s->seg_fs ? c->fsbase : 0); c->eax = rd32(a); break; }
        case 0xA3: { uint32_t a = fetch32(s) + (s->seg_fs ? c->fsbase : 0); wr32(a, c->eax); break; }
        case 0xA5: {   // movsd (rep)
            uint32_t n = s->rep ? c->ecx : 1;
            for (uint32_t i = 0; i < n; i++) { wr32(c->edi, rd32(c->esi)); c->esi += 4; c->edi += 4; }
            if (s->rep) c->ecx = 0;
            break;
        }
        case 0xA4: {
            uint32_t n = s->rep ? c->ecx : 1;
            for (uint32_t i = 0; i < n; i++) { wr8(c->edi, rd8(c->esi)); c->esi++; c->edi++; }
            if (s->rep) c->ecx = 0;
            break;
        }
        case 0xA9: logic_flags(s, c->eax & (s->op16 ? fetch16(s) : fetch32(s)), osz); break;
        case 0xA8: logic_flags(s, c->eax & fetch8(s), 1); break;
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7: set_reg(s, op & 7, 1, fetch8(s)); break;
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
            set_reg(s, op & 7, osz, s->op16 ? fetch16(s) : fetch32(s)); break;
        case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
            int size = (op & 1) ? osz : 1;
            Op o = modrm(s, fetch8(s), &regf);
            uint32_t n = (op == 0xC0 || op == 0xC1) ? fetch8(s) : (op == 0xD0 || op == 0xD1) ? 1 : (c->ecx & 0xFF);
            wr_op(s, o, size, shift(s, regf, rd_op(s, o, size), n, size));
            break;
        }
        case 0xC2: case 0xC3: {
            uint32_t n = op == 0xC2 ? fetch16(s) : 0;
            uint32_t a = pop(c); c->esp += n;
            if (a == entry_ret && c->esp == entry_esp + 4 + n) return;   // this frame's return
            // a `ret` used as a jump (the target was pushed): go on there
            if (is_dynamic(a)) { s->eip = a; break; }
            call_ind(c, a);   // a jump into translated code: it returns for this frame
            return;
        }
        case 0xC6: case 0xC7: { int size = op == 0xC6 ? 1 : osz; Op o = modrm(s, fetch8(s), &regf); uint32_t v = size == 1 ? fetch8(s) : size == 2 ? fetch16(s) : fetch32(s); wr_op(s, o, size, v); break; }
        case 0xC9: c->esp = c->ebp; c->ebp = pop(c); break;   // leave
        case 0xCC: bad(s, at, "int3");
        case 0xE8: {   // call rel32
            int32_t d = (int32_t)fetch32(s);
            uint32_t t = s->eip + (uint32_t)d;
            push(c, s->eip);
            call_ind(c, t);   // the callee pops the return address (translated, host function or interpreted)
            break;
        }
        case 0xE9: case 0xEB: {   // jmp
            uint32_t t;
            if (op == 0xE9) { int32_t d = (int32_t)fetch32(s); t = s->eip + (uint32_t)d; }
            else { int8_t d = (int8_t)fetch8(s); t = s->eip + (uint32_t)(int32_t)d; }
            if (is_dynamic(t)) { s->eip = t; break; }
            call_ind(c, t); return;   // tail call
        }
        case 0xF7: case 0xF6: {
            int size = op == 0xF6 ? 1 : osz;
            Op o = modrm(s, fetch8(s), &regf);
            uint32_t v = rd_op(s, o, size);
            switch (regf) {
            case 0: case 1: logic_flags(s, v & (size == 1 ? fetch8(s) : size == 2 ? fetch16(s) : fetch32(s)), size); break;
            case 2: wr_op(s, o, size, ~v); break;
            case 3: { uint32_t r = alu(s, 5, 0, v, size); s->cf = (v & mask(size)) != 0; wr_op(s, o, size, r); break; }
            case 4: if (size != 4) bad(s, at, "mul8/16"); { uint64_t r = (uint64_t)c->eax * v; c->eax = (uint32_t)r; c->edx = (uint32_t)(r >> 32); s->cf = s->of = c->edx != 0; } break;
            case 5: if (size != 4) bad(s, at, "imul8/16"); { int64_t r = (int64_t)(int32_t)c->eax * (int32_t)v; c->eax = (uint32_t)r; c->edx = (uint32_t)((uint64_t)r >> 32); s->cf = s->of = r != (int32_t)r; } break;
            case 6: if (size != 4 || !v) bad(s, at, "div"); { uint64_t n = ((uint64_t)c->edx << 32) | c->eax; c->eax = (uint32_t)(n / v); c->edx = (uint32_t)(n % v); } break;
            case 7: if (size != 4 || !v) bad(s, at, "idiv"); { int64_t n = (int64_t)(((uint64_t)c->edx << 32) | c->eax); c->eax = (uint32_t)(int32_t)(n / (int32_t)v); c->edx = (uint32_t)(int32_t)(n % (int32_t)v); } break;
            }
            break;
        }
        case 0xFE: case 0xFF: {
            int size = op == 0xFE ? 1 : osz;
            Op o = modrm(s, fetch8(s), &regf);
            switch (regf) {
            case 0: case 1: { uint32_t cf = s->cf; wr_op(s, o, size, alu(s, regf ? 5 : 0, rd_op(s, o, size), 1, size)); s->cf = cf; break; }
            case 2: { uint32_t t = rd_op(s, o, 4); push(c, s->eip); call_ind(c, t); break; }   // call r/m
            case 4: { uint32_t t = rd_op(s, o, 4); if (is_dynamic(t)) { s->eip = t; break; } call_ind(c, t); return; }   // jmp r/m
            case 6: push(c, rd_op(s, o, 4)); break;
            default: bad(s, at, "FF /3 or /5 (far call/jmp)");
            }
            break;
        }
        case 0xD9: case 0xDD: {   // x87: fld / fstp m32 m64, fstp st(0)
            uint8_t m = rd8(s->eip);
            if (op == 0xDD && m >= 0xD8 && m <= 0xDF) { s->eip++; FPOP(c); break; }   // fstp st(i): drop st0 (i=0)
            if (op == 0xD9 && m == 0xC9) { s->eip++; double t = ST(0); ST(0) = ST(1); ST(1) = t; break; }   // fxch
            Op o = modrm(s, fetch8(s), &regf);
            if (o.is_reg) bad(s, at, "x87 register form");
            if (regf == 0) FPUSH(c, op == 0xD9 ? (double)rdf(o.addr) : rdd(o.addr));
            else if (regf == 2 || regf == 3) { if (op == 0xD9) wrf(o.addr, (float)ST(0)); else wrd(o.addr, ST(0)); if (regf == 3) FPOP(c); }
            else bad(s, at, "x87 op");
            break;
        }
        case 0x0F: {
            uint8_t op2 = fetch8(s);
            if (op2 >= 0x80 && op2 <= 0x8F) { int32_t d = (int32_t)fetch32(s); if (cond(s, op2 & 15)) s->eip += (uint32_t)d; break; }
            if (op2 >= 0x90 && op2 <= 0x9F) { Op o = modrm(s, fetch8(s), &regf); wr_op(s, o, 1, (uint32_t)cond(s, op2 & 15)); break; }
            if (op2 >= 0x40 && op2 <= 0x4F) { Op o = modrm(s, fetch8(s), &regf); uint32_t v = rd_op(s, o, osz); if (cond(s, op2 & 15)) set_reg(s, regf, osz, v); break; }   // cmovcc
            switch (op2) {
            case 0xB6: case 0xB7: { Op o = modrm(s, fetch8(s), &regf); set_reg(s, regf, osz, rd_op(s, o, op2 == 0xB6 ? 1 : 2)); break; }
            case 0xBE: { Op o = modrm(s, fetch8(s), &regf); set_reg(s, regf, osz, (uint32_t)(int32_t)(int8_t)rd_op(s, o, 1)); break; }
            case 0xBF: { Op o = modrm(s, fetch8(s), &regf); set_reg(s, regf, osz, (uint32_t)(int32_t)(int16_t)rd_op(s, o, 2)); break; }
            case 0xAF: { Op o = modrm(s, fetch8(s), &regf); int64_t r = (int64_t)(int32_t)get_reg(s, regf, 4) * (int32_t)rd_op(s, o, 4); set_reg(s, regf, 4, (uint32_t)r); s->cf = s->of = r != (int32_t)r; break; }
            case 0xB1: {   // cmpxchg r/m32, r32
                Op o = modrm(s, fetch8(s), &regf);
                if (o.is_reg) bad(s, at, "cmpxchg reg");
                uint32_t expected = c->eax;
                int ok = __atomic_compare_exchange_n((uint32_t *)G2H(o.addr), &expected, get_reg(s, regf, 4), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                alu(s, 7, c->eax, expected, 4);
                if (!ok) c->eax = expected;
                s->zf = ok;
                break;
            }
            case 0xC1: {   // xadd r/m32, r32
                Op o = modrm(s, fetch8(s), &regf);
                if (o.is_reg) bad(s, at, "xadd reg");
                uint32_t add = get_reg(s, regf, 4);
                uint32_t old = __atomic_fetch_add((uint32_t *)G2H(o.addr), add, __ATOMIC_SEQ_CST);
                alu(s, 0, old, add, 4);
                set_reg(s, regf, 4, old);
                break;
            }
            case 0x10: case 0x11: {   // movss / movsd / movups between xmm and memory
                Op o = modrm(s, fetch8(s), &regf);
                XMM *x = &c->xmm[regf & 7];
                int n = s->rep ? 4 : s->repne ? 8 : 16;
                if (op2 == 0x10) {
                    if (o.is_reg) { XMM *y = &c->xmm[o.reg]; memcpy(x, y, (size_t)n); }
                    else { XMM v = {0}; memcpy(&v, G2H(o.addr), (size_t)n); if (n == 16) *x = v; else { memset(x, 0, 16); memcpy(x, &v, (size_t)n); } }
                } else {
                    if (o.is_reg) memcpy(&c->xmm[o.reg], x, (size_t)n); else memcpy(G2H(o.addr), x, (size_t)n);
                }
                break;
            }
            case 0x1F: { Op o = modrm(s, fetch8(s), &regf); (void)o; break; }   // nop r/m
            case 0x0B: bad(s, at, "ud2");
            default: bad(s, at, "unsupported 0F opcode");
            }
            break;
        }
        default:
            bad(s, at, "unsupported opcode");
        }
    }
}

// guest code made at run time: not in any image, and not a host function trampoline
static int is_dynamic(uint32_t a) { return a >= 0x01000000u && a < 0xFF000000u && !rt_module_of(a); }
static int dynamic_call(CPU *c, uint32_t t) {
    if (!is_dynamic(t)) return 0;
    static int trace = -1;
    if (trace < 0) trace = getenv("RT_INTERP_TRACE") != NULL;
    if (trace) rt_log("[interp] enter 0x%x (return address 0x%x)", t, rd32(c->esp));
    interp_run(c, t);
    return 1;
}
__attribute__((constructor)) static void interp_init(void) { rt_dynamic_call = dynamic_call; }
