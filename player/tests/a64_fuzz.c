// Tests the interpreter against a real AArch64 CPU (or qemu-aarch64): random instructions of every class it implements run once natively and once interpreted from the
// same registers and memory, and everything they can change is compared. Usage: a64_fuzz [iterations per class] [seed]
#define _GNU_SOURCE
#include "../a64_interp.h"
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef __APPLE__
#include <pthread.h>
#include <libkern/OSCacheControl.h>
#define MAP_ANONYMOUS MAP_ANON
#endif

typedef struct { a64_state st; uint64_t hostsp; } tstate;
_Static_assert(offsetof(a64_state, nzcv) == 264 && offsetof(a64_state, fpcr) == 268 && offsetof(a64_state, fpsr) == 272 && offsetof(a64_state, v) == 288 && offsetof(tstate, hostsp) == 800, "stub offsets");
extern char stub_begin[], stub_slot[], stub_end[];

static uint64_t rs = 88172645463325252ull;
static uint64_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs; }

enum { MEM = 1, LIT = 2, EXCL = 4, POSTRM = 8, IDX = 16, BR = 32 };
typedef struct { const char *name; uint32_t value, mask; int flags; } cls;
static const cls C[] = {
    {"adr/adrp", 0x10000000, 0x1f000000, 0}, {"add/sub imm", 0x11000000, 0x1f800000, 0}, {"logical imm", 0x12000000, 0x1f800000, 0},
    {"move wide", 0x12800000, 0x1f800000, 0}, {"bitfield", 0x13000000, 0x1f800000, 0}, {"extr", 0x13800000, 0x1f800000, 0},
    {"logical reg", 0x0a000000, 0x1f000000, 0}, {"add/sub shifted", 0x0b000000, 0x1f200000, 0}, {"add/sub extended", 0x0b200000, 0x1f200000, 0},
    {"adc/sbc", 0x1a000000, 0x1fe00000, 0}, {"ccmp/ccmn", 0x1a400000, 0x1fe00000, 0}, {"csel", 0x1a800000, 0x1fe00000, 0},
    {"2 source", 0x1ac00000, 0x5fe00000, 0}, {"1 source", 0x5ac00000, 0x5fe00000, 0}, {"3 source", 0x1b000000, 0x1f000000, 0},
    {"mrs/msr nzcv fpcr fpsr", 0xd51b4200, 0xffdfffc0 & ~0x20u, 0},
    {"ldst unsigned offset", 0x39000000, 0x3b000000, MEM}, {"ldst unscaled/pre/post", 0x38000000, 0x3b200000, MEM},
    {"ldst register offset", 0x38200800, 0x3b200c00, MEM | IDX}, {"ld literal", 0x18000000, 0x3b000000, LIT},
    {"ldst pair", 0x28000000, 0x3a000000, MEM}, {"exclusive/acquire/cas", 0x08000000, 0x3f000000, MEM | EXCL}, {"lse atomics", 0x38200000, 0x3f200c00, MEM | EXCL},
    {"ld1/st1", 0x0c000000, 0xbfbf0000, MEM}, {"ld1/st1 post", 0x0c800000, 0xbfa00000, MEM | POSTRM},
    {"fp scalar", 0x1e200000, 0x5f200000, 0}, {"fp 3 source", 0x1f000000, 0xff000000, 0}, {"fp fixed", 0x1e000000, 0x7f200000, 0},
    {"simd copy", 0x0e000400, 0x9fe08400, 0}, {"simd logical", 0x0e201c00, 0x9f20fc00, 0}, {"simd add/sub", 0x0e208400, 0x9f20fc00, 0},
    {"simd mod imm", 0x0f000400, 0x9ff80400, 0}, {"ext", 0x2e000000, 0xbfe08400, 0}, {"scalar dup", 0x5e000400, 0xffe0fc00, 0},
    {"hint/barrier", 0xd503201f, 0xfffff01f, 0},
    {"b/bl", 0x14000000, 0x7c000000, BR}, {"cbz/cbnz", 0x34000000, 0x7e000000, BR}, {"tbz/tbnz", 0x36000000, 0x7e000000, BR}, {"b.cond", 0x54000000, 0xff000010, BR},
    {"br/blr/ret", 0xd61f0000, 0xff9ffc1f, BR},
};

static uint8_t *g_page; static size_t g_slot;
static uint8_t g_mem[1 << 17] __attribute__((aligned(64))), g_snap[1 << 17], g_after[1 << 17];
static sigjmp_buf g_jb; static volatile int g_sig;
static void on_sig(int sig, siginfo_t *si, void *uc) { (void)si; (void)uc; g_sig = sig; siglongjmp(g_jb, 1); }

static int uses_x28(uint32_t i) { return (i & 31) == 28 || ((i >> 5) & 31) == 28 || ((i >> 16) & 31) == 28 || ((i >> 10) & 31) == 28; }

static void random_state(a64_state *s) {
    static const uint64_t edge[] = {0, 1, ~0ull, 0x7fffffffffffffffull, 0x8000000000000000ull, 0xffffffffull, 0x80000000ull, 0x7fffffffull, 0x100000000ull};
    memset(s, 0, sizeof *s);
    for (int r = 0; r < 31; r++) { uint64_t k = rnd() % 4; s->x[r] = k == 0 ? edge[rnd() % 9] : k == 1 ? rnd() % 256 : rnd(); }
    s->x[31] = (uint64_t)(g_mem + (1 << 15)) & ~15ull;
    s->nzcv = (uint32_t)(rnd() & 0xf) << 28;
    s->fpcr = (uint32_t)(rnd() & 0x7) << 22;   // RMode, FZ (DN / AHP left off: AHP changes half conversions, tested by its own value too)
    if (rnd() % 4 == 0) s->fpcr |= 1u << 25;
    static const uint64_t fsp[] = {0, 0x8000000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff0000000000001ull, 0x3ff0000000000000ull, 0x0000000000000001ull,
                                   0x000000007f800000ull, 0x000000007fc00000ull, 0x000000007f800001ull, 0x0000000080000000ull, 0x000000003f800000ull, 0x0000000000000001ull, 0x41e0000000000000ull, 0x43e0000000000000ull, 0x4f000000ull, 0x5f000000ull};
    for (int r = 0; r < 32; r++) for (int h = 0; h < 2; h++) { uint64_t k = rnd() % 3, v = k == 0 ? fsp[rnd() % 18] : k == 1 ? (rnd() % 2000) * 0x3ff0000000000000ull / 1000 : rnd(); memcpy(s->v[r] + 8 * h, &v, 8); }
}

static uint32_t g_next = 0xd503201f;   // the word after the slot: a nop, or for a branch test the instruction a taken branch skips
static int native(tstate *t, uint32_t insn) {
#ifdef __APPLE__
    pthread_jit_write_protect_np(0);
#endif
    *(uint32_t *)(g_page + g_slot) = insn; *(uint32_t *)(g_page + g_slot + 4) = g_next;
#ifdef __APPLE__
    pthread_jit_write_protect_np(1); sys_icache_invalidate(g_page, 64 + (size_t)(stub_end - stub_begin));
#else
    __builtin___clear_cache((char *)g_page, (char *)g_page + (stub_end - stub_begin));
#endif
    g_sig = 0;
    if (sigsetjmp(g_jb, 1)) { uint64_t z = 0; __asm__ volatile("msr fpcr, %0" :: "r"(z)); return g_sig; }
    ((void (*)(tstate *))g_page)(t);
    return 0;
}

static int same(const a64_state *a, const a64_state *b, char *why) {
#ifdef __APPLE__
    const int skip18 = 1;   // x18 is Apple's platform register: the kernel may clear it at any context switch, so the native side's value is not the instruction's
#else
    const int skip18 = 0;
#endif
    for (int r = 0; r < 32; r++) if (r != 28 && !(skip18 && r == 18) && a->x[r] != b->x[r]) { sprintf(why, "%s%d native %#llx interp %#llx", r == 31 ? "sp" : "x", r, (unsigned long long)a->x[r], (unsigned long long)b->x[r]); return 0; }
    if ((a->nzcv & 0xf0000000u) != (b->nzcv & 0xf0000000u)) { sprintf(why, "nzcv native %#x interp %#x", a->nzcv, b->nzcv); return 0; }
    if ((a->fpsr & 0x0800009f) != (b->fpsr & 0x0800009f)) { sprintf(why, "fpsr native %#x interp %#x", a->fpsr, b->fpsr); return 0; }
    for (int r = 0; r < 32; r++) if (memcmp(a->v[r], b->v[r], 16)) {
        uint64_t x[2], y[2]; memcpy(x, a->v[r], 16); memcpy(y, b->v[r], 16);
        sprintf(why, "v%d native %016llx:%016llx interp %016llx:%016llx", r, (unsigned long long)x[1], (unsigned long long)x[0], (unsigned long long)y[1], (unsigned long long)y[0]); return 0; }
    return 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int iters = argc > 1 ? atoi(argv[1]) : 20000; if (argc > 2) rs = strtoull(argv[2], 0, 0);
    size_t n = (size_t)(stub_end - stub_begin);
#ifdef __APPLE__
    g_page = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    pthread_jit_write_protect_np(0);
#else
    g_page = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (g_page == MAP_FAILED) { perror("mmap"); return 2; }
    for (size_t k = 0; k + 4 <= (1 << 16); k += 4) *(uint32_t *)(g_page + k) = (uint32_t)rnd();   // literal loads read around the stub
    g_page += 1 << 15; memcpy(g_page, stub_begin, n); g_slot = (size_t)(stub_slot - stub_begin);
#ifdef __APPLE__
    pthread_jit_write_protect_np(1);
#endif
    static uint8_t altstack[1 << 16]; stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack}; sigaltstack(&ss, NULL);
    struct sigaction sa = {.sa_sigaction = on_sig, .sa_flags = SA_SIGINFO | SA_ONSTACK}; sigaction(SIGILL, &sa, 0); sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    int fails = 0;
    for (unsigned c = 0; c < sizeof C / sizeof *C; c++) {
        int tested = 0, unsup = 0, undef = 0, bad = 0, tries = 0;
        while (tested < iters && tries < iters * 50) {
            tries++;
            uint32_t insn = (C[c].value & C[c].mask) | ((uint32_t)rnd() & ~C[c].mask);
            if (uses_x28(insn)) continue;
            if (C[c].flags & LIT) insn = (insn & ~(0x7ffffu << 5)) | ((uint32_t)((rnd() % 256) - 128) & 0x7ffff) << 5;
            if ((insn & 0xfffff000) == 0xd503f000 || (insn & 0xffffff1f) == 0xd503221f) continue;
            g_next = 0xd503201f; uint64_t end = 4;
            if (C[c].flags & BR) {   // every branch goes to slot + 8, skipping movz x27, #0x1234 at slot + 4
                g_next = 0xd282469b; end = 8;
                if (C[c].value == 0x14000000) insn = (insn & 0xfc000000) | 2;
                else if (C[c].value == 0x34000000 || C[c].value == 0x54000000) insn = (insn & ~(0x7ffffu << 5)) | (2u << 5);
                else if (C[c].value == 0x36000000) insn = (insn & ~(0x3fffu << 5)) | (2u << 5);
                if ((insn & 31) == 27 && C[c].value != 0xd61f0000) continue;
            }
            if (!a64_supported(insn)) {
                unsup++;
                if (getenv("GAPS") && !(C[c].flags & (MEM | LIT))) {   // valid on the CPU, not implemented: what a game's code could still stop on
                    tstate g; random_state(&g.st); if (!native(&g, insn)) { static int shown; if (shown++ < 400) printf("GAP %-20s %08x\n", C[c].name, insn); }
                }
                continue;
            }
            tstate t; random_state(&t.st);
            if (C[c].flags & MEM) {
                int rn = (insn >> 5) & 31; uint64_t base = (uint64_t)(g_mem + (1 << 15)) & ~((C[c].flags & EXCL) ? 63ull : 15ull);
                if (!(C[c].flags & EXCL)) base += (rnd() % 4) * 16;
                t.st.x[rn] = base;   // rn 31: sp
                if (C[c].flags & IDX) { int rm = (insn >> 16) & 31; if (rm == rn) continue; if (rm != 31) t.st.x[rm] = (((insn >> 13) & 7) & 4) ? (uint64_t)(int64_t)((int)(rnd() % 512) - 256) : rnd() % 256; }
                if (C[c].flags & POSTRM) { int rm = (insn >> 16) & 31; if (rm != rn && rm != 31) t.st.x[rm] = rnd() % 256; }
                if (C[c].flags & EXCL) { int rs2 = (insn >> 16) & 31; if (rs2 != rn && rs2 != 31 && (rnd() & 1)) t.st.x[rs2] = 0; }
            }
            if ((C[c].flags & BR) && C[c].value == 0xd61f0000) { int rn = (insn >> 5) & 31; if (rn == 27 || rn == 31) continue; t.st.x[rn] = (uint64_t)(g_page + g_slot + 8); }
            if (C[c].flags & BR) t.st.x[27] = 0;
            if (tested % 64 == 0) for (size_t k = 0; k < sizeof g_mem; k += 8) { uint64_t v = rnd(); memcpy(g_mem + k, &v, 8); }
            memcpy(g_snap, g_mem, sizeof g_mem);
            tstate nat = t; int sig = native(&nat, insn);
            if (sig) { undef++; if (sig != SIGILL) { printf("%-24s %08x: native signal %d (interp accepts it)\n", C[c].name, insn, sig); bad++; } continue; }
            memcpy(g_after, g_mem, sizeof g_mem); memcpy(g_mem, g_snap, sizeof g_mem);
            a64_state in = t.st; in.pc = (uint64_t)(g_page + g_slot);
            int rc = a64_run(&in, in.pc, in.pc + end, 0, NULL);
            char why[256] = "";
            if (rc != A64_LEFT || in.pc != (uint64_t)(g_page + g_slot + end)) sprintf(why, "interp rc %d pc +%lld", rc, (long long)(in.pc - (uint64_t)(g_page + g_slot)));
            else if (!same(&nat.st, &in, why)) {}
            else if (memcmp(g_after, g_mem, sizeof g_mem)) { size_t k = 0; while (g_after[k] == g_mem[k]) k++; sprintf(why, "memory differs at %+lld", (long long)((int64_t)k - (1 << 15))); }
            if (why[0]) { if (bad < 8) printf("%-24s %08x: %s\n", C[c].name, insn, why); bad++; }
            tested++;
        }
        fflush(stdout); printf("%-24s tested %6d  interp-unsupported %6d  undefined %5d  MISMATCH %d\n", C[c].name, tested, unsup, undef, bad);
        fails += bad;
    }
    printf(fails ? "FAIL: %d mismatches\n" : "ok\n", fails);
    return fails != 0;
}
