// nxnativeios: AArch64 interpreter for the code an nn::jit plugin writes (see a64_interp.h). Integer, branch, system and load / store instructions in C; floating point by
#if defined(__aarch64__) || defined(__arm64__)
// running the same instruction on this CPU with fixed registers (the phone is the AArch64 the code was made for, so results, NaNs and FPSR flags are the hardware's own).
// Tested instruction by instruction against a real AArch64 CPU (player/tests/a64_fuzz.c). An instruction it does not implement stops it with nothing done (A64_UNSUPPORTED).
#include "a64_interp.h"
#include <string.h>

#define BIT(i, n) (((i) >> (n)) & 1u)
static inline uint64_t F(uint32_t i, int hi, int lo) { return (i >> lo) & ((hi - lo == 31) ? 0xffffffffu : ((1u << (hi - lo + 1)) - 1)); }
static inline int64_t sx(uint64_t v, int n) { return n >= 64 ? (int64_t)v : (int64_t)(v << (64 - n)) >> (64 - n); }
static inline uint64_t ones(int n) { return n >= 64 ? ~0ull : ((1ull << n) - 1); }

#define XZ(r) ((r) == 31 ? 0 : s->x[r])
#define XS(r) (s->x[r])
static inline void wz(a64_state *s, int r, uint64_t v) { if (r != 31) s->x[r] = v; }
static inline void ws(a64_state *s, int r, uint64_t v) { s->x[r] = v; }
static inline uint64_t trunc_sf(uint64_t v, int sf) { return sf ? v : (uint32_t)v; }

#define NF 0x80000000u
#define ZF 0x40000000u
#define CF 0x20000000u
#define VF 0x10000000u

static uint64_t awc(uint64_t x, uint64_t y, unsigned c, int sf, uint32_t *flags) {
    uint64_t r; unsigned n, z, cy, v;
    if (sf) {
        unsigned __int128 u = (unsigned __int128)x + y + c; r = (uint64_t)u;
        __int128 si = (__int128)(int64_t)x + (int64_t)y + c;
        n = r >> 63; z = r == 0; cy = (unsigned)(u >> 64) & 1; v = si != (__int128)(int64_t)r;
    } else {
        uint64_t u = (uint64_t)(uint32_t)x + (uint32_t)y + c; r = (uint32_t)u;
        int64_t si = (int64_t)(int32_t)x + (int32_t)y + c;
        n = (r >> 31) & 1; z = r == 0; cy = (u >> 32) & 1; v = si != (int64_t)(int32_t)r;
    }
    if (flags) *flags = (n ? NF : 0) | (z ? ZF : 0) | (cy ? CF : 0) | (v ? VF : 0);
    return r;
}
static inline uint32_t nz_flags(uint64_t r, int sf) { r = trunc_sf(r, sf); return ((sf ? r >> 63 : r >> 31) & 1 ? NF : 0) | (r == 0 ? ZF : 0); }

static int cond_holds(uint32_t nzcv, unsigned cond) {
    int n = !!(nzcv & NF), z = !!(nzcv & ZF), c = !!(nzcv & CF), v = !!(nzcv & VF), r;
    switch (cond >> 1) {
    case 0: r = z; break; case 1: r = c; break; case 2: r = n; break; case 3: r = v; break;
    case 4: r = c && !z; break; case 5: r = n == v; break; case 6: r = n == v && !z; break; default: r = 1;
    }
    return (cond & 1) && cond != 15 ? !r : r;
}

static uint64_t ror(uint64_t v, unsigned a, int w) { a %= w; if (!a) return v & ones(w); v &= ones(w); return ((v >> a) | (v << (w - a))) & ones(w); }
static uint64_t shift(uint64_t v, unsigned type, unsigned a, int sf) {
    int w = sf ? 64 : 32; v &= ones(w);
    switch (type) {
    case 0: return a >= (unsigned)w ? 0 : (v << a) & ones(w);
    case 1: return a >= (unsigned)w ? 0 : v >> a;
    case 2: return (uint64_t)(sx(v, w) >> (a >= (unsigned)w ? w - 1 : a)) & ones(w);
    default: return ror(v, a, w);
    }
}
static uint64_t extend(uint64_t v, unsigned opt, unsigned sh) {
    switch (opt) {
    case 0: v = (uint8_t)v; break; case 1: v = (uint16_t)v; break; case 2: v = (uint32_t)v; break; case 3: break;
    case 4: v = (uint64_t)(int64_t)(int8_t)v; break; case 5: v = (uint64_t)(int64_t)(int16_t)v; break; case 6: v = (uint64_t)(int64_t)(int32_t)v; break; default: break;
    }
    return v << sh;
}
static uint64_t replicate(uint64_t e, int esize) { uint64_t r = 0; for (int i = 0; i < 64; i += esize) r |= e << i; return r; }
// DecodeBitMasks: 0 when reserved
static int bitmasks(unsigned n, unsigned imms, unsigned immr, int immediate, int width, uint64_t *wmask, uint64_t *tmask) {
    unsigned x = (n << 6) | (~imms & 0x3f); int len = -1;
    for (int i = 6; i >= 0; i--) if (x >> i & 1) { len = i; break; }
    if (len < 1) return 0;
    unsigned levels = (unsigned)ones(len);
    if (immediate && (imms & levels) == levels) return 0;
    unsigned S = imms & levels, R = immr & levels, d = (S - R) & levels; int esize = 1 << len;
    if (esize > width) return 0;
    uint64_t welem = ones(S + 1), telem = ones(d + 1);
    if (wmask) *wmask = replicate(ror(welem, R, esize), esize) & ones(width);
    if (tmask) *tmask = replicate(telem, esize) & ones(width);
    return 1;
}

// ---- memory ----
static inline uint64_t ld(uint64_t a, int size) {
    switch (size) { case 1: return *(volatile uint8_t *)a; case 2: { uint16_t v; memcpy(&v, (void *)a, 2); return v; } case 4: { uint32_t v; memcpy(&v, (void *)a, 4); return v; }
                    default: { uint64_t v; memcpy(&v, (void *)a, 8); return v; } }
}
static inline void st(uint64_t a, int size, uint64_t v) {
    switch (size) { case 1: *(volatile uint8_t *)a = (uint8_t)v; break; case 2: { uint16_t w = (uint16_t)v; memcpy((void *)a, &w, 2); break; }
                    case 4: { uint32_t w = (uint32_t)v; memcpy((void *)a, &w, 4); break; } default: memcpy((void *)a, &v, 8); }
}
static __thread uint64_t g_excl_addr = 1, g_excl_val[2]; static __thread int g_excl_size;

// ---- vector registers ----
static inline uint64_t vlo(a64_state *s, int r) { uint64_t v; memcpy(&v, s->v[r], 8); return v; }
static inline void vset(a64_state *s, int r, const void *src, int bytes) { memset(s->v[r], 0, 16); memcpy(s->v[r], src, bytes); }   // a scalar write clears the rest
static inline uint64_t velem(a64_state *s, int r, int idx, int esz) { uint64_t v = 0; memcpy(&v, s->v[r] + idx * esz, esz); return v; }
static inline void velem_set(a64_state *s, int r, int idx, int esz, uint64_t v) { memcpy(s->v[r] + idx * esz, &v, esz); }

// ---- floating point on the hardware (FPCR is the guest's while a64_run runs) ----
#define FP2(nm, ins) \
    static uint64_t nm##_s(uint64_t a, uint64_t b) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fmov s2, %w2\n " ins " s0, s1, s2\n fmov %w0, s0" : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "v2"); return (uint32_t)r; } \
    static uint64_t nm##_d(uint64_t a, uint64_t b) { uint64_t r; __asm__ volatile("fmov d1, %1\n fmov d2, %2\n " ins " d0, d1, d2\n fmov %0, d0" : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "v2"); return r; }
FP2(fmul, "fmul") FP2(fdiv, "fdiv") FP2(fadd, "fadd") FP2(fsub, "fsub") FP2(fmax, "fmax") FP2(fmin, "fmin") FP2(fmaxnm, "fmaxnm") FP2(fminnm, "fminnm") FP2(fnmul, "fnmul")
#define FP3(nm, ins) \
    static uint64_t nm##_s(uint64_t a, uint64_t b, uint64_t c) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fmov s2, %w2\n fmov s3, %w3\n " ins " s0, s1, s2, s3\n fmov %w0, s0" : "=r"(r) : "r"(a), "r"(b), "r"(c) : "v0", "v1", "v2", "v3"); return (uint32_t)r; } \
    static uint64_t nm##_d(uint64_t a, uint64_t b, uint64_t c) { uint64_t r; __asm__ volatile("fmov d1, %1\n fmov d2, %2\n fmov d3, %3\n " ins " d0, d1, d2, d3\n fmov %0, d0" : "=r"(r) : "r"(a), "r"(b), "r"(c) : "v0", "v1", "v2", "v3"); return r; }
FP3(fmadd, "fmadd") FP3(fmsub, "fmsub") FP3(fnmadd, "fnmadd") FP3(fnmsub, "fnmsub")
#define FP1(nm, ins) \
    static uint64_t nm##_s(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n " ins " s0, s1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "v1"); return (uint32_t)r; } \
    static uint64_t nm##_d(uint64_t a) { uint64_t r; __asm__ volatile("fmov d1, %1\n " ins " d0, d1\n fmov %0, d0" : "=r"(r) : "r"(a) : "v0", "v1"); return r; }
FP1(fsqrt, "fsqrt") FP1(frintn, "frintn") FP1(frintp, "frintp") FP1(frintm, "frintm") FP1(frintz, "frintz") FP1(frinta, "frinta") FP1(frintx, "frintx") FP1(frinti, "frinti")
static uint64_t fcvt_sd(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fcvt d0, s1\n fmov %0, d0" : "=r"(r) : "r"(a) : "v0", "v1"); return r; }
static uint64_t fcvt_ds(uint64_t a) { uint64_t r; __asm__ volatile("fmov d1, %1\n fcvt s0, d1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "v1"); return (uint32_t)r; }
static uint64_t fcvt_hs(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fcvt s0, h1\n fmov %w0, s0" : "=r"(r) : "r"(a & 0xffff) : "v0", "v1"); return (uint32_t)r; }
static uint64_t fcvt_sh(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fcvt h0, s1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "v1"); return r & 0xffff; }
static uint64_t fcvt_hd(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n fcvt d0, h1\n fmov %0, d0" : "=r"(r) : "r"(a & 0xffff) : "v0", "v1"); return r; }
static uint64_t fcvt_dh(uint64_t a) { uint64_t r; __asm__ volatile("fmov d1, %1\n fcvt h0, d1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "v1"); return r & 0xffff; }
static uint32_t fcmp_s(uint64_t a, uint64_t b, int e) { uint64_t r; if (e) { __asm__ volatile("fmov s1, %w1\n fmov s2, %w2\n fcmpe s1, s2\n mrs %0, nzcv" : "=r"(r) : "r"(a), "r"(b) : "v1", "v2", "cc"); }
                                                     else { __asm__ volatile("fmov s1, %w1\n fmov s2, %w2\n fcmp s1, s2\n mrs %0, nzcv" : "=r"(r) : "r"(a), "r"(b) : "v1", "v2", "cc"); } return (uint32_t)r; }
static uint32_t fcmp_d(uint64_t a, uint64_t b, int e) { uint64_t r; if (e) { __asm__ volatile("fmov d1, %1\n fmov d2, %2\n fcmpe d1, d2\n mrs %0, nzcv" : "=r"(r) : "r"(a), "r"(b) : "v1", "v2", "cc"); }
                                                     else { __asm__ volatile("fmov d1, %1\n fmov d2, %2\n fcmp d1, d2\n mrs %0, nzcv" : "=r"(r) : "r"(a), "r"(b) : "v1", "v2", "cc"); } return (uint32_t)r; }
// float -> integer: rmode-specific mnemonics, w / x destinations, s / d sources
#define F2I(nm) \
    static uint64_t nm##_ws(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n " #nm " %w0, s1" : "=r"(r) : "r"(a) : "v1"); return (uint32_t)r; } \
    static uint64_t nm##_wd(uint64_t a) { uint64_t r; __asm__ volatile("fmov d1, %1\n " #nm " %w0, d1" : "=r"(r) : "r"(a) : "v1"); return (uint32_t)r; } \
    static uint64_t nm##_xs(uint64_t a) { uint64_t r; __asm__ volatile("fmov s1, %w1\n " #nm " %0, s1" : "=r"(r) : "r"(a) : "v1"); return r; } \
    static uint64_t nm##_xd(uint64_t a) { uint64_t r; __asm__ volatile("fmov d1, %1\n " #nm " %0, d1" : "=r"(r) : "r"(a) : "v1"); return r; }
F2I(fcvtns) F2I(fcvtps) F2I(fcvtms) F2I(fcvtzs) F2I(fcvtnu) F2I(fcvtpu) F2I(fcvtmu) F2I(fcvtzu) F2I(fcvtas) F2I(fcvtau)
typedef uint64_t (*f2i_t)(uint64_t);
static const f2i_t g_f2i[10][4] = {
#define R(nm) {nm##_ws, nm##_wd, nm##_xs, nm##_xd}
    R(fcvtns), R(fcvtps), R(fcvtms), R(fcvtzs), R(fcvtnu), R(fcvtpu), R(fcvtmu), R(fcvtzu), R(fcvtas), R(fcvtau)
#undef R
};
#define I2F(nm) \
    static uint64_t nm##_sw(uint64_t a) { uint64_t r; __asm__ volatile(#nm " s0, %w1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0"); return (uint32_t)r; } \
    static uint64_t nm##_dw(uint64_t a) { uint64_t r; __asm__ volatile(#nm " d0, %w1\n fmov %0, d0" : "=r"(r) : "r"(a) : "v0"); return r; } \
    static uint64_t nm##_sx(uint64_t a) { uint64_t r; __asm__ volatile(#nm " s0, %1\n fmov %w0, s0" : "=r"(r) : "r"(a) : "v0"); return (uint32_t)r; } \
    static uint64_t nm##_dx(uint64_t a) { uint64_t r; __asm__ volatile(#nm " d0, %1\n fmov %0, d0" : "=r"(r) : "r"(a) : "v0"); return r; }
I2F(scvtf) I2F(ucvtf)

static uint64_t vfp_imm(unsigned imm8, int dbl) {   // VFPExpandImm
    unsigned sgn = imm8 >> 7, b6 = (imm8 >> 6) & 1, low = imm8 & 0x3f;
    if (dbl) return ((uint64_t)sgn << 63) | ((uint64_t)(!b6) << 62) | ((b6 ? 0xffull : 0) << 54) | ((uint64_t)low << 48);
    return ((uint64_t)sgn << 31) | ((uint64_t)(!b6) << 30) | ((b6 ? 0x1fu : 0) << 25) | ((uint64_t)low << 19);
}

// ---- system registers the generated code may read or write ----
#define SYSREG(o0, o1, cn, cm, o2) (((o0) << 14) | ((o1) << 11) | ((cn) << 7) | ((cm) << 3) | (o2))

enum { OK = 0, UNSUP = -1 };

static int ldst(a64_state *s, uint32_t i, int dry);
static int dp_reg(a64_state *s, uint32_t i, int dry);
static int dp_imm(a64_state *s, uint32_t i, int dry);
static int simd_fp(a64_state *s, uint32_t i, int dry);

// 1: a branch was taken (pc set); 0: fall through; UNSUP
static int branch(a64_state *s, uint32_t i, int dry) {
    uint64_t pc = s->pc;
    if ((i & 0x7c000000) == 0x14000000) { if (dry) return 0; if (i >> 31) s->x[30] = pc + 4; s->pc = pc + (uint64_t)(sx(F(i, 25, 0), 26) * 4); return 1; }   // B, BL
    if ((i & 0x7e000000) == 0x34000000) {   // CBZ, CBNZ
        if (dry) return 0;
        uint64_t v = trunc_sf(XZ(F(i, 4, 0)), BIT(i, 31)); int nz = BIT(i, 24);
        if ((v != 0) == nz) { s->pc = pc + (uint64_t)(sx(F(i, 23, 5), 19) * 4); return 1; } return 0;
    }
    if ((i & 0x7e000000) == 0x36000000) {   // TBZ, TBNZ
        if (dry) return 0;
        unsigned b = (BIT(i, 31) << 5) | F(i, 23, 19); int nz = BIT(i, 24);
        if (((XZ(F(i, 4, 0)) >> b) & 1) == (unsigned)nz) { s->pc = pc + (uint64_t)(sx(F(i, 18, 5), 14) * 4); return 1; } return 0;
    }
    if ((i & 0xff000010) == 0x54000000) { if (dry) return 0; if (cond_holds(s->nzcv, F(i, 3, 0))) { s->pc = pc + (uint64_t)(sx(F(i, 23, 5), 19) * 4); return 1; } return 0; }   // B.cond
    if ((i & 0xfffffc1f) == 0xd61f0000 || (i & 0xfffffc1f) == 0xd63f0000 || (i & 0xfffffc1f) == 0xd65f0000) {   // BR, BLR, RET
        if (dry) return 0;
        uint64_t t = XZ(F(i, 9, 5)); if (F(i, 22, 21) == 1) s->x[30] = pc + 4; s->pc = t; return 1;
    }
    return UNSUP;
}

static int sys(a64_state *s, uint32_t i, int dry) {
    if ((i & 0xfffff01f) == 0xd503201f) {   // HINT: NOP, YIELD, WFE, ..., BTI have no effect here; the pointer authentication ones (which change registers) are not implemented
        unsigned h = F(i, 11, 5);
        return (h <= 6 || (h >= 16 && h <= 20) || h == 32 || h == 34 || h == 36 || h == 38) ? OK : UNSUP;
    }
    if ((i & 0xfffff0ff) == 0xd503305f) { if (!dry) g_excl_addr = 1; return OK; }   // CLREX
    if ((i & 0xfffff09f) == 0xd503309f || (i & 0xfffff0ff) == 0xd50330df) { if (!dry) __sync_synchronize(); return OK; }   // DSB, DMB, ISB
    if ((i & 0xfff80000) == 0xd5080000) {   // SYS: cache maintenance (DC CVAU, IC IVAU, ...) has nothing to do for interpreted code; DC ZVA zeroes
        unsigned op1 = F(i, 18, 16), cn = F(i, 15, 12), cm = F(i, 11, 8), op2 = F(i, 7, 5);
        if (op1 == 3 && cn == 7 && cm == 4 && op2 == 1) { if (!dry) { uint64_t za = XZ(F(i, 4, 0)) & ~63ull; memset((void *)(uintptr_t)za, 0, 64); }; return OK; }
        if (cn == 7) return OK;
        return UNSUP;
    }
    if ((i & 0xffe00000) == 0xd5200000 || (i & 0xffe00000) == 0xd5000000) {   // MRS / MSR (register)
        if (!BIT(i, 20)) return UNSUP;   // MSR (immediate) and the like
        int rd = (int)F(i, 4, 0), l = BIT(i, 21);
        unsigned o0 = 2 + BIT(i, 19), o1 = F(i, 18, 16), cn = F(i, 15, 12), cm = F(i, 11, 8), o2 = F(i, 7, 5);
        unsigned k = SYSREG(o0, o1, cn, cm, o2);
        if (k == SYSREG(3, 3, 4, 2, 0)) { if (!dry) { if (l) wz(s, rd, s->nzcv); else s->nzcv = (uint32_t)XZ(rd) & 0xf0000000u; } return OK; }
        if (k == SYSREG(3, 3, 4, 4, 0)) { if (!dry) { if (l) wz(s, rd, s->fpcr); else { s->fpcr = (uint32_t)XZ(rd); uint64_t v = s->fpcr; __asm__ volatile("msr fpcr, %0" :: "r"(v)); } } return OK; }
        if (k == SYSREG(3, 3, 4, 4, 1)) { if (!dry) { if (l) { uint64_t v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); wz(s, rd, v); } else { uint64_t v = XZ(rd); __asm__ volatile("msr fpsr, %0" :: "r"(v)); } } return OK; }
        if (l && k == SYSREG(3, 3, 13, 0, 2)) { if (!dry) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); wz(s, rd, v); } return OK; }
        if (l && k == SYSREG(3, 3, 13, 0, 3)) { if (!dry) { uint64_t v; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(v)); wz(s, rd, v); } return OK; }
        if (l && k == SYSREG(3, 3, 14, 0, 2)) { if (!dry) { uint64_t v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); wz(s, rd, v); } return OK; }
        if (l && k == SYSREG(3, 3, 14, 0, 0)) { if (!dry) { uint64_t v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); wz(s, rd, v); } return OK; }
        if (l && k == SYSREG(3, 3, 0, 0, 7)) { if (!dry) { uint64_t v; __asm__ volatile("mrs %0, dczid_el0" : "=r"(v)); wz(s, rd, v); } return OK; }
        return UNSUP;
    }
    return UNSUP;
}

static int dp_imm(a64_state *s, uint32_t i, int dry) {
    int sf = BIT(i, 31), rd = (int)F(i, 4, 0), rn = (int)F(i, 9, 5); unsigned op = F(i, 28, 23);
    if ((op >> 1) == 0x10) {   // ADR, ADRP
        if (dry) return OK;
        int64_t imm = sx((F(i, 23, 5) << 2) | F(i, 30, 29), 21);
        wz(s, rd, BIT(i, 31) ? (s->pc & ~0xfffull) + (uint64_t)(imm << 12) : s->pc + (uint64_t)imm); return OK;
    }
    if (op == 0x22) {   // ADD / SUB (immediate)
        if (dry) return OK;
        uint64_t imm = F(i, 21, 10) << (BIT(i, 22) ? 12 : 0); int sub = BIT(i, 30), S = BIT(i, 29); uint32_t fl;
        uint64_t r = sub ? awc(XS(rn), ~imm, 1, sf, &fl) : awc(XS(rn), imm, 0, sf, &fl);
        if (S) { s->nzcv = fl; wz(s, rd, r); } else ws(s, rd, r);
        return OK;
    }
    if (op == 0x24) {   // logical (immediate)
        uint64_t m; if (!bitmasks(BIT(i, 22), F(i, 15, 10), F(i, 21, 16), 1, sf ? 64 : 32, &m, NULL) || (!sf && BIT(i, 22))) return UNSUP;
        if (dry) return OK;
        uint64_t a = trunc_sf(XZ(rn), sf), r;
        switch (F(i, 30, 29)) {
        case 0: r = a & m; ws(s, rd, r); break; case 1: r = a | m; ws(s, rd, r); break; case 2: r = a ^ m; ws(s, rd, r); break;
        default: r = a & m; s->nzcv = nz_flags(r, sf); wz(s, rd, r);
        }
        return OK;
    }
    if (op == 0x25) {   // MOVN, MOVZ, MOVK
        unsigned opc = F(i, 30, 29), hw = F(i, 22, 21); if (opc == 1 || (!sf && hw > 1)) return UNSUP;
        if (dry) return OK;
        uint64_t imm = F(i, 20, 5) << (hw * 16);
        if (opc == 0) wz(s, rd, trunc_sf(~imm, sf)); else if (opc == 2) wz(s, rd, imm);
        else wz(s, rd, trunc_sf((XZ(rd) & ~(0xffffull << (hw * 16))) | imm, sf));
        return OK;
    }
    if (op == 0x26) {   // SBFM, BFM, UBFM
        unsigned opc = F(i, 30, 29), N = BIT(i, 22), immr = F(i, 21, 16), imms = F(i, 15, 10); int w = sf ? 64 : 32;
        uint64_t wm, tm; if (opc == 3 || N != (unsigned)sf || !bitmasks(N, imms, immr, 0, w, &wm, &tm)) return UNSUP;
        if (!sf && (immr > 31 || imms > 31)) return UNSUP;
        if (dry) return OK;
        uint64_t src = trunc_sf(XZ(rn), sf), dst = opc == 1 ? trunc_sf(XZ(rd), sf) : 0;
        uint64_t bot = (dst & ~wm) | (ror(src, immr, w) & wm);
        uint64_t top = opc == 0 ? (((src >> imms) & 1) ? ones(w) : 0) : dst;
        wz(s, rd, ((top & ~tm) | (bot & tm)) & ones(w));
        return OK;
    }
    if (op == 0x27) {   // EXTR
        if (F(i, 30, 29) || BIT(i, 21) || BIT(i, 22) != (unsigned)sf) return UNSUP;
        unsigned lsb = F(i, 15, 10); if (!sf && lsb > 31) return UNSUP;
        if (dry) return OK;
        int w = sf ? 64 : 32; uint64_t hi = trunc_sf(XZ(rn), sf), lo = trunc_sf(XZ((int)F(i, 20, 16)), sf);
        wz(s, rd, lsb ? ((lo >> lsb) | (hi << (w - lsb))) & ones(w) : lo);
        return OK;
    }
    return UNSUP;
}

static int dp_reg(a64_state *s, uint32_t i, int dry) {
    int sf = BIT(i, 31), rd = (int)F(i, 4, 0), rn = (int)F(i, 9, 5), rm = (int)F(i, 20, 16);
    if ((i & 0x1f000000) == 0x0a000000) {   // logical (shifted register)
        unsigned amt = F(i, 15, 10); if (!sf && amt > 31) return UNSUP;
        if (dry) return OK;
        uint64_t a = trunc_sf(XZ(rn), sf), b = shift(XZ(rm), F(i, 23, 22), amt, sf), r;
        if (BIT(i, 21)) b = ~b & ones(sf ? 64 : 32);
        switch (F(i, 30, 29)) { case 0: r = a & b; break; case 1: r = a | b; break; case 2: r = a ^ b; break; default: r = a & b; s->nzcv = nz_flags(r, sf); }
        wz(s, rd, r); return OK;
    }
    if ((i & 0x1f200000) == 0x0b000000) {   // ADD / SUB (shifted register)
        unsigned amt = F(i, 15, 10), t = F(i, 23, 22); if (t == 3 || (!sf && amt > 31)) return UNSUP;
        if (dry) return OK;
        uint64_t b = shift(XZ(rm), t, amt, sf); uint32_t fl;
        uint64_t r = BIT(i, 30) ? awc(XZ(rn), ~b, 1, sf, &fl) : awc(XZ(rn), b, 0, sf, &fl);
        if (BIT(i, 29)) s->nzcv = fl; wz(s, rd, r); return OK;
    }
    if ((i & 0x1f200000) == 0x0b200000) {   // ADD / SUB (extended register)
        unsigned sh = F(i, 12, 10); if (sh > 4 || F(i, 23, 22)) return UNSUP;
        if (dry) return OK;
        uint64_t b = extend(XZ(rm), F(i, 15, 13), sh); uint32_t fl;
        uint64_t r = BIT(i, 30) ? awc(XS(rn), ~b, 1, sf, &fl) : awc(XS(rn), b, 0, sf, &fl);
        if (BIT(i, 29)) { s->nzcv = fl; wz(s, rd, r); } else ws(s, rd, r);
        return OK;
    }
    if ((i & 0x1fe00000) == 0x1a000000) {   // ADC, SBC (S)
        if (F(i, 15, 10)) return UNSUP;
        if (dry) return OK;
        uint64_t b = XZ(rm); uint32_t fl; unsigned c = !!(s->nzcv & CF);
        uint64_t r = BIT(i, 30) ? awc(XZ(rn), ~b, c, sf, &fl) : awc(XZ(rn), b, c, sf, &fl);
        if (BIT(i, 29)) s->nzcv = fl; wz(s, rd, r); return OK;
    }
    if ((i & 0x1fe00000) == 0x1a400000) {   // CCMN, CCMP (register / immediate)
        if (!BIT(i, 29) || BIT(i, 10) || BIT(i, 4)) return UNSUP;
        if (dry) return OK;
        if (cond_holds(s->nzcv, F(i, 15, 12))) {
            uint64_t b = BIT(i, 11) ? (uint64_t)rm : XZ(rm); uint32_t fl;
            if (BIT(i, 30)) awc(XZ(rn), ~b, 1, sf, &fl); else awc(XZ(rn), b, 0, sf, &fl);
            s->nzcv = fl;
        } else s->nzcv = (uint32_t)F(i, 3, 0) << 28;
        return OK;
    }
    if ((i & 0x1fe00000) == 0x1a800000) {   // CSEL, CSINC, CSINV, CSNEG
        if (BIT(i, 29) || BIT(i, 11)) return UNSUP;
        if (dry) return OK;
        uint64_t r;
        if (cond_holds(s->nzcv, F(i, 15, 12))) r = XZ(rn);
        else { r = XZ(rm); unsigned o = (BIT(i, 30) << 1) | BIT(i, 10); if (o == 1) r = r + 1; else if (o == 2) r = ~r; else if (o == 3) r = (uint64_t)-(int64_t)r; }
        wz(s, rd, trunc_sf(r, sf)); return OK;
    }
    if ((i & 0x5fe00000) == 0x1ac00000) {   // data processing (2 source)
        if (BIT(i, 29)) return UNSUP;
        unsigned op = F(i, 15, 10); uint64_t a = trunc_sf(XZ(rn), sf), b = trunc_sf(XZ(rm), sf), r; int w = sf ? 64 : 32;
        switch (op) {
        case 2: if (dry) return OK; r = b ? a / b : 0; break;
        case 3: if (dry) return OK;
            if (!b) r = 0; else if (sf) r = ((int64_t)a == INT64_MIN && (int64_t)b == -1) ? a : (uint64_t)((int64_t)a / (int64_t)b);
            else r = ((int32_t)a == INT32_MIN && (int32_t)b == -1) ? a : (uint32_t)((int32_t)a / (int32_t)b);
            break;
        case 8: case 9: case 10: case 11: if (dry) return OK; r = shift(a, op - 8, (unsigned)(b % (unsigned)w), sf); break;
        case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: {   // CRC32B/H/W/X, CRC32CB/H/W/X
            unsigned sz = op & 3; if ((sz == 3) != (unsigned)sf) return UNSUP;
            if (dry) return OK;
            uint32_t crc = (uint32_t)XZ(rn), poly = (op & 4) ? 0x82f63b78u : 0xedb88320u; uint64_t d = XZ(rm); int nb = 8 << sz;
            for (int k = 0; k < nb; k++) { uint32_t bit = (crc ^ (uint32_t)(d >> k)) & 1; crc = (crc >> 1) ^ (bit ? poly : 0); }
            wz(s, rd, crc); return OK;
        }
        default: return UNSUP;
        }
        wz(s, rd, trunc_sf(r, sf)); return OK;
    }
    if ((i & 0x5fe00000) == 0x5ac00000) {   // data processing (1 source)
        if (BIT(i, 29) || F(i, 20, 16)) return UNSUP;
        unsigned op = F(i, 15, 10); uint64_t a = trunc_sf(XZ(rn), sf), r = 0; int w = sf ? 64 : 32;
        switch (op) {
        case 0: if (dry) return OK; for (int k = 0; k < w; k++) if (a >> k & 1) r |= 1ull << (w - 1 - k); break;   // RBIT
        case 1: if (dry) return OK; for (int k = 0; k < w; k += 16) r |= (uint64_t)__builtin_bswap16((uint16_t)(a >> k)) << k; break;   // REV16
        case 2: if (dry) return OK; if (sf) r = ((uint64_t)__builtin_bswap32((uint32_t)a)) | ((uint64_t)__builtin_bswap32((uint32_t)(a >> 32)) << 32); else r = __builtin_bswap32((uint32_t)a); break;   // REV32 / REV (32)
        case 3: if (!sf) return UNSUP; if (dry) return OK; r = __builtin_bswap64(a); break;   // REV
        case 4: if (dry) return OK; r = a ? (uint64_t)(sf ? __builtin_clzll(a) : __builtin_clz((uint32_t)a)) : (uint64_t)w; break;   // CLZ
        case 5: if (dry) return OK; { uint64_t t = (a ^ (a >> 1)) & ones(w - 1); r = t ? (uint64_t)((w - 2) - (63 - __builtin_clzll(t))) : (uint64_t)(w - 1); } break;   // CLS
        default: return UNSUP;
        }
        wz(s, rd, trunc_sf(r, sf)); return OK;
    }
    if ((i & 0x1f000000) == 0x1b000000) {   // data processing (3 source)
        unsigned op = (F(i, 30, 29) << 4) | (F(i, 23, 21) << 1) | BIT(i, 15); int ra = (int)F(i, 14, 10);
        uint64_t a = XZ(rn), b = XZ(rm), c = XZ(ra), r;
        switch (op) {
        case 0x0: if (dry) return OK; r = trunc_sf(c + a * b, sf); break;                                  // MADD
        case 0x1: if (dry) return OK; r = trunc_sf(c - a * b, sf); break;                                  // MSUB
        case 0x2: if (!sf) return UNSUP; if (dry) return OK; r = c + (uint64_t)((int64_t)(int32_t)a * (int64_t)(int32_t)b); break;   // SMADDL
        case 0x3: if (!sf) return UNSUP; if (dry) return OK; r = c - (uint64_t)((int64_t)(int32_t)a * (int64_t)(int32_t)b); break;   // SMSUBL
        case 0x4: if (!sf) return UNSUP; if (dry) return OK; r = (uint64_t)(((__int128)(int64_t)a * (int64_t)b) >> 64); break;     // SMULH
        case 0xa: if (!sf) return UNSUP; if (dry) return OK; r = c + (uint64_t)(uint32_t)a * (uint32_t)b; break;                     // UMADDL
        case 0xb: if (!sf) return UNSUP; if (dry) return OK; r = c - (uint64_t)(uint32_t)a * (uint32_t)b; break;                     // UMSUBL
        case 0xc: if (!sf) return UNSUP; if (dry) return OK; r = (uint64_t)(((unsigned __int128)a * b) >> 64); break;                // UMULH
        default: return UNSUP;
        }
        wz(s, rd, r); return OK;
    }
    return UNSUP;
}

// ---- loads and stores ----
static int vreg_size(unsigned size, unsigned opc) { return BIT(opc, 1) ? (size == 0 ? 16 : 0) : (1 << size); }   // B H S D Q; 0 = invalid
static void vload(a64_state *s, int rt, uint64_t a, int sz) { uint8_t b[16] = {0}; memcpy(b, (void *)a, sz); vset(s, rt, b, 16); }
static void vstore(a64_state *s, int rt, uint64_t a, int sz) { memcpy((void *)a, s->v[rt], sz); }
// one register: integer (V=0) or SIMD&FP (V=1), opc as in the "load / store register" encodings. UNSUP for invalid ones
static int ldst_one(a64_state *s, int V, unsigned size, unsigned opc, int rt, uint64_t a, int dry) {
    if (V) {
        int sz = vreg_size(size, opc); if (!sz) return UNSUP;
        if (dry) return OK;
        if (opc & 1) vload(s, rt, a, sz); else vstore(s, rt, a, sz);
        return OK;
    }
    int sz = 1 << size;
    switch (opc) {
    case 0: if (dry) return OK; st(a, sz, XZ(rt)); return OK;
    case 1: if (dry) return OK; wz(s, rt, ld(a, sz)); return OK;
    case 2: if (size == 3) return OK;   // PRFM
            if (dry) return OK; wz(s, rt, (uint64_t)sx(ld(a, sz), sz * 8)); return OK;
    default: if (size >= 2) return UNSUP; if (dry) return OK; wz(s, rt, (uint32_t)sx(ld(a, sz), sz * 8)); return OK;
    }
}
static int ldst(a64_state *s, uint32_t i, int dry) {
    int rt = (int)F(i, 4, 0), rn = (int)F(i, 9, 5), V = BIT(i, 26); unsigned size = F(i, 31, 30), opc = F(i, 23, 22);
    if ((i & 0x3b000000) == 0x39000000) {   // unsigned offset
        int scale = V && BIT(opc, 1) ? 4 : (int)size;
        if (!(V && BIT(opc, 1)) || size == 0) {}
        uint64_t a = XS(rn) + (F(i, 21, 10) << scale);
        return ldst_one(s, V, size, opc, rt, a, dry);
    }
    if ((i & 0x3b200000) == 0x38000000) {   // unscaled, post-index, pre-index (no unprivileged: 10)
        unsigned k = F(i, 11, 10); if (k == 2) return UNSUP;
        int64_t imm = sx(F(i, 20, 12), 9); uint64_t base = XS(rn);
        if (k != 0 && !V && rn == rt && rn != 31 && opc != 0 && !(opc == 2 && size == 3)) return UNSUP;   // writeback into the loaded register: unpredictable
        uint64_t a = k == 1 ? base : base + (uint64_t)imm;
        int r = ldst_one(s, V, size, opc, rt, a, dry); if (r || dry) return r;
        if (k != 0) ws(s, rn, base + (uint64_t)imm);
        return OK;
    }
    if ((i & 0x3b200c00) == 0x38200800) {   // register offset
        unsigned opt = F(i, 15, 13); if (!BIT(opt, 1)) return UNSUP;
        int scale = V && BIT(opc, 1) ? 4 : (int)size;
        uint64_t a = XS(rn) + extend(XZ((int)F(i, 20, 16)), opt, BIT(i, 12) ? (unsigned)scale : 0);
        return ldst_one(s, V, size, opc, rt, a, dry);
    }
    if ((i & 0x3b000000) == 0x18000000) {   // load literal
        uint64_t a = s->pc + (uint64_t)(sx(F(i, 23, 5), 19) * 4); unsigned o = F(i, 31, 30);
        if (V) { if (o == 3) return UNSUP; if (dry) return OK; vload(s, rt, a, 4 << o); return OK; }
        if (o == 3) return OK;   // PRFM (literal)
        if (dry) return OK;
        if (o == 0) wz(s, rt, ld(a, 4)); else if (o == 1) wz(s, rt, ld(a, 8)); else wz(s, rt, (uint64_t)(int64_t)(int32_t)ld(a, 4));
        return OK;
    }
    if ((i & 0x3a000000) == 0x28000000) {   // load / store pair (no-allocate, post-index, offset, pre-index)
        unsigned k = F(i, 24, 23); int L = BIT(i, 22), rt2 = (int)F(i, 14, 10); unsigned o = F(i, 31, 30);
        int sz, sgn = 0;
        if (V) { if (o == 3) return UNSUP; sz = 4 << o; }
        else { if (o == 3 || (o == 1 && !L) || (o == 1 && k == 0)) return UNSUP; sz = o == 2 ? 8 : 4; sgn = o == 1; }
        if (L && rt == rt2) return UNSUP;
        if (!V && (k == 1 || k == 3) && rn != 31 && (rn == rt || rn == rt2)) return UNSUP;
        if (dry) return OK;
        int64_t imm = sx(F(i, 21, 15), 7) * sz; uint64_t base = XS(rn), a = k == 1 ? base : base + (uint64_t)imm;
        if (V) { if (L) { vload(s, rt, a, sz); vload(s, rt2, a + sz, sz); } else { vstore(s, rt, a, sz); vstore(s, rt2, a + sz, sz); } }
        else if (L) { uint64_t x1 = ld(a, sz), x2 = ld(a + sz, sz); if (sgn) { x1 = (uint64_t)(int64_t)(int32_t)x1; x2 = (uint64_t)(int64_t)(int32_t)x2; } wz(s, rt, x1); wz(s, rt2, x2); }
        else { uint64_t x1 = XZ(rt), x2 = XZ(rt2); st(a, sz, x1); st(a + sz, sz, x2); }
        if (k == 1 || k == 3) ws(s, rn, base + (uint64_t)imm);
        return OK;
    }
    if ((i & 0x3f000000) == 0x08000000) {   // load / store exclusive, acquire / release
        unsigned o2 = BIT(i, 23), L = BIT(i, 22), o1 = BIT(i, 21), o0 = BIT(i, 15); int rs = (int)F(i, 20, 16), rt2 = (int)F(i, 14, 10);
        int sz = 1 << size; uint64_t a = XS(rn);
        if (o2 == 1 && o1 == 0) {   // LDAR / STLR / LDLAR / STLLR
            if (rt2 != 31 || rs != 31) return UNSUP;
            if (dry) return OK;
            if (L) { uint64_t v = 0; __atomic_load((uint8_t *)a, (uint8_t *)&v, __ATOMIC_SEQ_CST); switch (sz) { case 2: v = __atomic_load_n((uint16_t *)a, __ATOMIC_SEQ_CST); break; case 4: v = __atomic_load_n((uint32_t *)a, __ATOMIC_SEQ_CST); break; case 8: v = __atomic_load_n((uint64_t *)a, __ATOMIC_SEQ_CST); break; } wz(s, rt, v); }
            else { uint64_t v = XZ(rt); switch (sz) { case 1: __atomic_store_n((uint8_t *)a, (uint8_t)v, __ATOMIC_SEQ_CST); break; case 2: __atomic_store_n((uint16_t *)a, (uint16_t)v, __ATOMIC_SEQ_CST); break; case 4: __atomic_store_n((uint32_t *)a, (uint32_t)v, __ATOMIC_SEQ_CST); break; default: __atomic_store_n((uint64_t *)a, v, __ATOMIC_SEQ_CST); } }
            return OK;
        }
        if (o2 == 0 && o1 == 0) {   // LDXR / LDAXR / STXR / STLXR (single register)
            if (rt2 != 31) return UNSUP;
            if (!L && (rs == rt || (rs == rn && rn != 31))) return UNSUP;
            if (L && rs != 31) return UNSUP;
            if (dry) return OK;
            (void)o0;
            if (L) { uint64_t v; switch (sz) { case 1: v = __atomic_load_n((uint8_t *)a, __ATOMIC_SEQ_CST); break; case 2: v = __atomic_load_n((uint16_t *)a, __ATOMIC_SEQ_CST); break; case 4: v = __atomic_load_n((uint32_t *)a, __ATOMIC_SEQ_CST); break; default: v = __atomic_load_n((uint64_t *)a, __ATOMIC_SEQ_CST); }
                     g_excl_addr = a; g_excl_size = sz; g_excl_val[0] = v; wz(s, rt, v); }
            else {
                int ok = 0; uint64_t v = XZ(rt), e = g_excl_val[0];
                if (g_excl_addr == a && g_excl_size == sz) switch (sz) {
                    case 1: { uint8_t x = (uint8_t)e; ok = __atomic_compare_exchange_n((uint8_t *)a, &x, (uint8_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
                    case 2: { uint16_t x = (uint16_t)e; ok = __atomic_compare_exchange_n((uint16_t *)a, &x, (uint16_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
                    case 4: { uint32_t x = (uint32_t)e; ok = __atomic_compare_exchange_n((uint32_t *)a, &x, (uint32_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); break; }
                    default: { uint64_t x = e; ok = __atomic_compare_exchange_n((uint64_t *)a, &x, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }
                }
                g_excl_addr = 1; wz(s, rs, ok ? 0 : 1);
            }
            return OK;
        }
        if (o2 == 1 && o1 == 1 && rt2 == 31) {   // CAS, CASA, CASL, CASAL
            if (dry) return OK;
            uint64_t e = XZ(rs), v = XZ(rt), old;
            switch (sz) {
            case 1: { uint8_t x = (uint8_t)e; __atomic_compare_exchange_n((uint8_t *)a, &x, (uint8_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); old = x; break; }
            case 2: { uint16_t x = (uint16_t)e; __atomic_compare_exchange_n((uint16_t *)a, &x, (uint16_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); old = x; break; }
            case 4: { uint32_t x = (uint32_t)e; __atomic_compare_exchange_n((uint32_t *)a, &x, (uint32_t)v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); old = x; break; }
            default: { uint64_t x = e; __atomic_compare_exchange_n((uint64_t *)a, &x, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); old = x; }
            }
            wz(s, rs, old); return OK;
        }
        return UNSUP;
    }
    if ((i & 0x3b200c00) == 0x38200000 && !V) {   // atomic memory operations (LSE): LDADD, LDCLR, LDEOR, LDSET, SWP (the min / max ones are not used by plugins seen so far)
        unsigned o3 = BIT(i, 15), op = F(i, 14, 12); int rs = (int)F(i, 20, 16); int sz = 1 << size; uint64_t a = XS(rn);
        if (!(o3 == 0 && op <= 3) && !(o3 == 1 && op == 0)) return UNSUP;
        if (dry) return OK;
        uint64_t v = XZ(rs), old = 0;
#define AMO(T) { T *p = (T *)a; T x = (T)v; T r; \
        if (o3) r = __atomic_exchange_n(p, x, __ATOMIC_SEQ_CST); \
        else switch (op) { case 0: r = __atomic_fetch_add(p, x, __ATOMIC_SEQ_CST); break; case 1: r = __atomic_fetch_and(p, (T)~x, __ATOMIC_SEQ_CST); break; \
                           case 2: r = __atomic_fetch_xor(p, x, __ATOMIC_SEQ_CST); break; default: r = __atomic_fetch_or(p, x, __ATOMIC_SEQ_CST); } old = r; }
        switch (sz) { case 1: AMO(uint8_t) break; case 2: AMO(uint16_t) break; case 4: AMO(uint32_t) break; default: AMO(uint64_t) }
#undef AMO
        wz(s, rt, old); return OK;
    }
    if ((i & 0xbfbf0000) == 0x0c000000 || (i & 0xbfa00000) == 0x0c800000) {   // LD1 / ST1 (multiple structures, 1-4 registers), no offset or post-index
        unsigned op = F(i, 15, 12); int Q = BIT(i, 30), L = BIT(i, 22), nreg;
        switch (op) { case 7: nreg = 1; break; case 10: nreg = 2; break; case 6: nreg = 3; break; case 2: nreg = 4; break; default: return UNSUP; }
        if (dry) return OK;
        int bytes = Q ? 16 : 8; uint64_t a = XS(rn);
        for (int k = 0; k < nreg; k++) { int r = (rt + k) & 31; if (L) { uint8_t b[16] = {0}; memcpy(b, (void *)(a + (uint64_t)(k * bytes)), bytes); memcpy(s->v[r], b, 16); } else memcpy((void *)(a + (uint64_t)(k * bytes)), s->v[r], bytes); }
        if (BIT(i, 23)) { int rm = (int)F(i, 20, 16); ws(s, rn, a + (rm == 31 ? (uint64_t)(nreg * bytes) : XZ(rm))); }
        return OK;
    }
    return UNSUP;
}

// ---- SIMD and floating point ----
static int fp_type_size(unsigned ptype) { return ptype == 0 ? 4 : ptype == 1 ? 8 : 0; }   // half precision arithmetic is not implemented
static int simd_fp(a64_state *s, uint32_t i, int dry) {
    int rd = (int)F(i, 4, 0), rn = (int)F(i, 9, 5), rm = (int)F(i, 20, 16);
    unsigned ptype = F(i, 23, 22);
    if ((i & 0x5f200000) == 0x1e200000) {   // scalar floating point (M = 0, S = 0)
        if (BIT(i, 31) || BIT(i, 29)) {
            if (!((i & 0x7f200000) == 0x1e200000 && F(i, 15, 10) == 0)) return UNSUP;   // only the integer conversions have sf
        }
        int sz = fp_type_size(ptype);
        if (F(i, 15, 10) == 0) {   // conversion between floating point and integer
            int sf = BIT(i, 31); unsigned rmode = F(i, 20, 19), op = F(i, 18, 16);
            if (op == 6 || op == 7) {   // FMOV general <-> FP
                if (rmode == 1 && ptype == 2 && sf) { if (dry) return OK; if (op == 6) wz(s, rd, velem(s, rn, 1, 8)); else velem_set(s, rd, 1, 8, XZ(rn)); return OK; }   // FMOV Xd, Vn.D[1] / Vd.D[1], Xn
                if (rmode != 0) return UNSUP;
                if (!((ptype == 0 && !sf) || (ptype == 1 && sf) || ptype == 3)) return UNSUP;
                if (dry) return OK;
                int bytes = ptype == 3 ? 2 : ptype == 0 ? 4 : 8;
                if (op == 6) wz(s, rd, velem(s, rn, 0, bytes)); else { uint64_t v = XZ(rn) & ones(bytes * 8); vset(s, rd, &v, bytes); }
                return OK;
            }
            if (!sz) return UNSUP;
            if (op <= 1 || op == 4 || op == 5) {   // FP -> integer
                int k; if (op <= 1) k = (op ? 4 : 0) + (int)rmode; else { if (rmode) return UNSUP; k = op == 4 ? 8 : 9; }
                if (dry) return OK;
                uint64_t a = velem(s, rn, 0, sz); wz(s, rd, g_f2i[k][(sf << 1) | (sz == 8)](a)); return OK;
            }
            if (op == 2 || op == 3) {   // integer -> FP
                if (rmode) return UNSUP;
                if (dry) return OK;
                uint64_t a = XZ(rn), r;
                if (op == 2) r = sz == 4 ? (sf ? scvtf_sx(a) : scvtf_sw(a)) : (sf ? scvtf_dx(a) : scvtf_dw(a));
                else r = sz == 4 ? (sf ? ucvtf_sx(a) : ucvtf_sw(a)) : (sf ? ucvtf_dx(a) : ucvtf_dw(a));
                vset(s, rd, &r, sz); return OK;
            }
            return UNSUP;
        }
        if (!sz && !(F(i, 14, 10) == 0x10 && (F(i, 20, 15) == 4 || F(i, 20, 15) == 5))) return UNSUP;   // FCVT from half is allowed
        if (F(i, 14, 10) == 0x10) {   // 1 source
            unsigned op = F(i, 20, 15); uint64_t a = velem(s, rn, 0, ptype == 3 ? 2 : sz), r;
            switch (op) {
            case 0: if (dry) return OK; r = a; break;
            case 1: if (dry) return OK; r = a & ~(1ull << (sz * 8 - 1)); break;
            case 2: if (dry) return OK; r = a ^ (1ull << (sz * 8 - 1)); break;
            case 3: if (dry) return OK; r = sz == 4 ? fsqrt_s(a) : fsqrt_d(a); break;
            case 4: case 5: case 7: {   // FCVT
                unsigned to = op & 3, from = ptype; if (to == from || to == 2 || from == 2) return UNSUP;
                if (dry) return OK;
                uint64_t c = from == 0 ? (to == 1 ? fcvt_sd(a) : fcvt_sh(a)) : from == 1 ? (to == 0 ? fcvt_ds(a) : fcvt_dh(a)) : (to == 0 ? fcvt_hs(a) : fcvt_hd(a));
                vset(s, rd, &c, to == 0 ? 4 : to == 1 ? 8 : 2); return OK;
            }
            case 8: if (dry) return OK; r = sz == 4 ? frintn_s(a) : frintn_d(a); break;
            case 9: if (dry) return OK; r = sz == 4 ? frintp_s(a) : frintp_d(a); break;
            case 10: if (dry) return OK; r = sz == 4 ? frintm_s(a) : frintm_d(a); break;
            case 11: if (dry) return OK; r = sz == 4 ? frintz_s(a) : frintz_d(a); break;
            case 12: if (dry) return OK; r = sz == 4 ? frinta_s(a) : frinta_d(a); break;
            case 14: if (dry) return OK; r = sz == 4 ? frintx_s(a) : frintx_d(a); break;
            case 15: if (dry) return OK; r = sz == 4 ? frinti_s(a) : frinti_d(a); break;
            default: return UNSUP;
            }
            vset(s, rd, &r, sz); return OK;
        }
        if (F(i, 13, 10) == 8 && F(i, 15, 14) == 0) {   // FCMP, FCMPE
            unsigned o2 = F(i, 4, 0); if (o2 & 7) return UNSUP;
            if (dry) return OK;
            uint64_t a = velem(s, rn, 0, sz), b = (o2 & 8) ? 0 : velem(s, rm, 0, sz);
            s->nzcv = sz == 4 ? fcmp_s(a, b, o2 >> 4) : fcmp_d(a, b, o2 >> 4); s->nzcv &= 0xf0000000u; return OK;
        }
        if (F(i, 12, 10) == 4) {   // FMOV (scalar, immediate)
            if (F(i, 9, 5)) return UNSUP;
            if (dry) return OK;
            uint64_t v = vfp_imm(F(i, 20, 13), sz == 8); vset(s, rd, &v, sz); return OK;
        }
        if (F(i, 11, 10) == 1) {   // FCCMP, FCCMPE
            if (dry) return OK;
            if (cond_holds(s->nzcv, F(i, 15, 12))) { uint64_t a = velem(s, rn, 0, sz), b = velem(s, rm, 0, sz); s->nzcv = (sz == 4 ? fcmp_s(a, b, BIT(i, 4)) : fcmp_d(a, b, BIT(i, 4))) & 0xf0000000u; }
            else s->nzcv = (uint32_t)F(i, 3, 0) << 28;
            return OK;
        }
        if (F(i, 11, 10) == 2) {   // 2 source
            unsigned op = F(i, 15, 12); if (op > 8) return UNSUP;
            if (dry) return OK;
            uint64_t a = velem(s, rn, 0, sz), b = velem(s, rm, 0, sz), r;
            static uint64_t (*const t[9][2])(uint64_t, uint64_t) = {{fmul_s, fmul_d}, {fdiv_s, fdiv_d}, {fadd_s, fadd_d}, {fsub_s, fsub_d}, {fmax_s, fmax_d}, {fmin_s, fmin_d},
                                                                    {fmaxnm_s, fmaxnm_d}, {fminnm_s, fminnm_d}, {fnmul_s, fnmul_d}};
            r = t[op][sz == 8](a, b); vset(s, rd, &r, sz); return OK;
        }
        if (F(i, 11, 10) == 3) {   // FCSEL
            if (dry) return OK;
            uint64_t r = velem(s, cond_holds(s->nzcv, F(i, 15, 12)) ? rn : rm, 0, sz); vset(s, rd, &r, sz); return OK;
        }
        return UNSUP;
    }
    if ((i & 0xff000000) == 0x1f000000) {   // FMADD, FMSUB, FNMADD, FNMSUB
        int sz = fp_type_size(ptype); if (!sz) return UNSUP;
        if (dry) return OK;
        uint64_t a = velem(s, rn, 0, sz), b = velem(s, rm, 0, sz), c = velem(s, (int)F(i, 14, 10), 0, sz), r;
        unsigned o = (BIT(i, 21) << 1) | BIT(i, 15);
        // fmadd d, n, m, a = a + n*m
        switch (o) { case 0: r = sz == 4 ? fmadd_s(a, b, c) : fmadd_d(a, b, c); break; case 1: r = sz == 4 ? fmsub_s(a, b, c) : fmsub_d(a, b, c); break;
                     case 2: r = sz == 4 ? fnmadd_s(a, b, c) : fnmadd_d(a, b, c); break; default: r = sz == 4 ? fnmsub_s(a, b, c) : fnmsub_d(a, b, c); }
        vset(s, rd, &r, sz); return OK;
    }
    if ((i & 0x7f200000) == 0x1e000000) {   // conversion between floating point and fixed point
        int sz = fp_type_size(ptype), sf = BIT(i, 31); unsigned rmode = F(i, 20, 19), op = F(i, 18, 16), scale = F(i, 15, 10), fb = 64 - scale;
        if (!sz || (!sf && scale < 32)) return UNSUP;
        if (rmode == 3 && op <= 1) {   // FCVTZS / FCVTZU (fixed): the value times 2^fbits (exact; its overflow / inexact flags are not the conversion's, only a flushed input's IDC is), then converted
            if (dry) return OK;
            uint64_t a = velem(s, rn, 0, sz), m = sz == 4 ? (uint64_t)((127 + fb) << 23) : (uint64_t)(1023 + fb) << 52, f0, f1;
            __asm__ volatile("mrs %0, fpsr" : "=r"(f0));
            uint64_t p = sz == 4 ? fmul_s(a, m) : fmul_d(a, m);
            __asm__ volatile("mrs %0, fpsr" : "=r"(f1)); f0 |= f1 & 0x80; __asm__ volatile("msr fpsr, %0" :: "r"(f0));
            wz(s, rd, g_f2i[op ? 7 : 3][(sf << 1) | (sz == 8)](p)); return OK;
        }
        if (rmode == 0 && (op == 2 || op == 3)) {   // SCVTF / UCVTF (fixed)
            if (dry) return OK;
            uint64_t a = XZ(rn), r;
            if (op == 2) r = sz == 4 ? (sf ? scvtf_sx(a) : scvtf_sw(a)) : (sf ? scvtf_dx(a) : scvtf_dw(a));
            else r = sz == 4 ? (sf ? ucvtf_sx(a) : ucvtf_sw(a)) : (sf ? ucvtf_dx(a) : ucvtf_dw(a));
            uint64_t m = sz == 4 ? (uint64_t)((127 - fb) << 23) : (uint64_t)(1023 - fb) << 52;
            r = sz == 4 ? fmul_s(r, m) : fmul_d(r, m);
            vset(s, rd, &r, sz); return OK;
        }
        return UNSUP;
    }
    // Advanced SIMD: the moves, logic and immediates a code generator uses for copies and constants
    int Q = BIT(i, 30);
    if ((i & 0x9fe08400) == 0x0e000400) {   // copy: DUP (element / general), INS (general / element), SMOV, UMOV
        unsigned imm5 = F(i, 20, 16), imm4 = F(i, 14, 11), op = BIT(i, 29); int esz = 0, k;
        for (k = 0; k < 4; k++) if (imm5 >> k & 1) { esz = 1 << k; break; }
        if (!esz) return UNSUP;
        int idx = (int)(imm5 >> (k + 1));
        if (op) {   // INS (element)
            if (!Q) return UNSUP;
            if (dry) return OK;
            velem_set(s, rd, idx, esz, velem(s, rn, (int)(imm4 >> k), esz)); return OK;
        }
        switch (imm4) {
        case 0: { if (esz == 8 && !Q) return UNSUP; if (dry) return OK; uint64_t e = velem(s, rn, idx, esz); uint8_t b[16] = {0}; for (int j = 0; j < (Q ? 16 : 8); j += esz) memcpy(b + j, &e, esz); memcpy(s->v[rd], b, 16); return OK; }   // DUP (element)
        case 1: { if (esz == 8 && !Q) return UNSUP; if (dry) return OK; uint64_t e = XZ(rn); uint8_t b[16] = {0}; for (int j = 0; j < (Q ? 16 : 8); j += esz) memcpy(b + j, &e, esz); memcpy(s->v[rd], b, 16); return OK; }   // DUP (general)
        case 3: { if (!Q) return UNSUP; if (dry) return OK; velem_set(s, rd, idx, esz, XZ(rn)); return OK; }   // INS (general)
        case 5: { if (esz == 8 || (esz == 4 && !Q)) return UNSUP; if (dry) return OK; uint64_t e = (uint64_t)sx(velem(s, rn, idx, esz), esz * 8); wz(s, rd, Q ? e : (uint32_t)e); return OK; }   // SMOV
        case 7: { if ((esz == 8) != Q) return UNSUP; if (dry) return OK; wz(s, rd, velem(s, rn, idx, esz)); return OK; }   // UMOV
        default: return UNSUP;
        }
    }
    if ((i & 0x9f200400) == 0x0e200400 && F(i, 15, 11) == 3) {   // three same, logical: AND BIC ORR ORN EOR BSL BIT BIF
        unsigned o = (BIT(i, 29) << 2) | F(i, 23, 22);
        if (dry) return OK;
        uint64_t r[2];
        for (int h = 0; h < 2; h++) {
            uint64_t a = velem(s, rn, h, 8), b = velem(s, rm, h, 8), d = velem(s, rd, h, 8);
            switch (o) { case 0: r[h] = a & b; break; case 1: r[h] = a & ~b; break; case 2: r[h] = a | b; break; case 3: r[h] = a | ~b; break;
                         case 4: r[h] = a ^ b; break; case 5: r[h] = (d & a) | (~d & b); break; case 6: r[h] = (d & ~b) | (a & b); break; default: r[h] = (d & b) | (a & ~b); }
        }
        if (!Q) r[1] = 0;
        memcpy(s->v[rd], r, 16); return OK;
    }
    if ((i & 0x9f200400) == 0x0e200400 && F(i, 15, 11) == 0x10) {   // three same: ADD, SUB
        unsigned size = F(i, 23, 22); if (size == 3 && !Q) return UNSUP;
        if (dry) return OK;
        int esz = 1 << size, n = (Q ? 16 : 8) / esz; uint8_t b[16] = {0};
        for (int j = 0; j < n; j++) { uint64_t a = velem(s, rn, j, esz), c = velem(s, rm, j, esz), r = BIT(i, 29) ? a - c : a + c; memcpy(b + j * esz, &r, esz); }
        memcpy(s->v[rd], b, 16); return OK;
    }
    if ((i & 0x9ff80400) == 0x0f000400) {   // modified immediate: MOVI, MVNI, ORR, BIC, FMOV (vector)
        if (BIT(i, 11)) return UNSUP;   // FMOV (vector, half precision)
        unsigned cmode = F(i, 15, 12), op = BIT(i, 29), imm8 = (F(i, 18, 16) << 5) | F(i, 9, 5);
        uint64_t imm; int orr_bic = 0;
        switch (cmode >> 1) {
        case 0: case 1: case 2: case 3: imm = replicate((uint64_t)imm8 << (8 * (cmode >> 1)), 32); orr_bic = cmode & 1; break;
        case 4: case 5: imm = replicate((uint64_t)imm8 << (8 * ((cmode >> 1) & 1)), 16); orr_bic = cmode & 1; break;
        case 6: imm = replicate(cmode & 1 ? ((uint64_t)imm8 << 16) | 0xffff : ((uint64_t)imm8 << 8) | 0xff, 32); break;
        default:
            if (cmode == 14 && !op) imm = replicate(imm8, 8);
            else if (cmode == 14) { imm = 0; for (int k = 0; k < 8; k++) if (imm8 >> k & 1) imm |= 0xffull << (8 * k); }
            else if (!op) imm = replicate(vfp_imm(imm8, 0), 32);
            else { if (!Q) return UNSUP; imm = vfp_imm(imm8, 1); }
        }
        if (dry) return OK;
        uint64_t r[2];
        for (int h = 0; h < 2; h++) {
            uint64_t d = velem(s, rd, h, 8);
            if (orr_bic) r[h] = op ? d & ~imm : d | imm;
            else r[h] = (op && cmode < 14) ? ~imm : imm;
        }
        if (!Q) r[1] = 0;
        memcpy(s->v[rd], r, 16); return OK;
    }
    if ((i & 0xbfe08400) == 0x2e000000) {   // EXT
        unsigned pos = F(i, 14, 11); if (!Q && pos > 7) return UNSUP;
        if (dry) return OK;
        uint8_t cat[32], r[16] = {0}; int n = Q ? 16 : 8;
        memcpy(cat, s->v[rn], n); memcpy(cat + n, s->v[rm], n); memcpy(r, cat + pos, n); memcpy(s->v[rd], r, 16); return OK;
    }
    if ((i & 0xffe0fc00) == 0x5e000400) {   // DUP (element, scalar): MOV Bd/Hd/Sd/Dd, Vn.T[i]
        unsigned imm5 = F(i, 20, 16); int esz = 0, k; for (k = 0; k < 4; k++) if (imm5 >> k & 1) { esz = 1 << k; break; }
        if (!esz) return UNSUP;
        if (dry) return OK;
        uint64_t e = velem(s, rn, (int)(imm5 >> (k + 1)), esz); vset(s, rd, &e, esz); return OK;
    }
    return UNSUP;
}

static int step(a64_state *s, uint32_t i, int dry) {
    unsigned op0 = F(i, 28, 25);
    if ((op0 & 0xe) == 0x8) return dp_imm(s, i, dry);
    if ((op0 & 0xe) == 0xa) {
        if ((i & 0xffc00000) == 0xd5000000) return sys(s, i, dry);
        int r = branch(s, i, dry); return r == UNSUP ? UNSUP : r;
    }
    if ((op0 & 0x5) == 0x4) return ldst(s, i, dry);
    if ((op0 & 0x7) == 0x5) return dp_reg(s, i, dry);
    if ((op0 & 0x7) == 0x7) return simd_fp(s, i, dry);
    return UNSUP;
}

int a64_supported(uint32_t insn) { a64_state s; memset(&s, 0, sizeof s); return step(&s, insn, 1) != UNSUP; }

int a64_run(a64_state *s, uint64_t lo, uint64_t hi, uint64_t max_steps, uint64_t *steps) {
    uint64_t host_fpcr, host_fpsr, n = 0; int rc;
    __asm__ volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(host_fpcr), "=r"(host_fpsr));
    g_excl_addr = 1;   // the exclusive monitor does not survive leaving the code (as an exception return clears it): a store-exclusive with no load-exclusive in this run fails, and its loop tries again
    { uint64_t c = s->fpcr, f = s->fpsr; __asm__ volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(c), "r"(f)); }
    for (;;) {
        if (s->pc < lo || s->pc >= hi || (s->pc & 3)) { rc = A64_LEFT; break; }
        if (max_steps && n >= max_steps) { rc = A64_LIMIT; break; }
        uint32_t i = *(const uint32_t *)s->pc;
        int r = step(s, i, 0);
        if (r == UNSUP) { rc = A64_UNSUPPORTED; break; }
        if (r == 0) s->pc += 4;
        n++;
    }
    { uint64_t f; __asm__ volatile("mrs %0, fpsr" : "=r"(f)); s->fpsr = (uint32_t)f; }
    __asm__ volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(host_fpcr), "r"(host_fpsr));
    if (steps) *steps = n;
    return rc;
}
#endif
