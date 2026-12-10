// nxnativeios: the code an nn::jit plugin writes, run on an iPhone without running code made at run time (Super Mario 64 in Super Mario 3D All-Stars).
// The plugin itself is one of the game's rewritten NROs and runs natively; it writes its code into plain read-write memory. When the game branches there, the CPU faults
// (the page is not executable): the fault hook copies the thread's registers and resumes it in interp_entry, which steps the code with the interpreter (hle_jit_a64.c)
// until it branches out (a call into the game, a return). It then hands the registers back through a BRK the trap hook catches, so the native code continues with exactly the
// state the interpreted code left. A native function that returns into the code memory faults again and the interpreter takes over there. Slow, but every request the plugin
// answers is captured (DM_JIT_CAPTURE, hle_jit.c), and NXnativeiOS builds the image that serves them at full speed from those captures.
#ifdef A64_GLUE_TEST
#include "tests/glue_test.h"   // the same logic under Linux (qemu-aarch64): player/tests/glue_test.c
#else
#include "hle.h"
#include <TargetConditionals.h>
#endif
#if defined(__aarch64__) || defined(__arm64__)
#include "a64_interp.h"
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <stdatomic.h>
#include <unistd.h>
#include <sys/ucontext.h>

void crash_set_trap_hook(int (*fn)(ucontext_t *uc));

typedef struct { a64_state st; uint64_t runs, steps; _Atomic(pthread_t) owner; } ictx;
#define NCTX 512
static ictx g_ctx[NCTX]; static _Atomic int g_nctx;   // one per thread that ever ran the code: no malloc and no thread-local variable in a signal handler (the first use of one can allocate)
static uint64_t g_lo, g_hi;
static _Atomic uint64_t g_entries, g_steps;
#define EXIT_BRK 0xd420d420u   // brk #0x6a1

__attribute__((noinline, noreturn)) static void interp_entry(ictx *c);

// The signal frame's registers: Darwin's mcontext (iOS), or Linux's for the test
#ifdef __APPLE__
static uint64_t uc_pc(ucontext_t *uc) { return uc->uc_mcontext->__ss.__pc; }
static void uc_get(ucontext_t *uc, a64_state *s) {
    for (int i = 0; i < 29; i++) s->x[i] = uc->uc_mcontext->__ss.__x[i];
    s->x[29] = uc->uc_mcontext->__ss.__fp; s->x[30] = uc->uc_mcontext->__ss.__lr; s->x[31] = uc->uc_mcontext->__ss.__sp; s->pc = uc->uc_mcontext->__ss.__pc;
    s->nzcv = uc->uc_mcontext->__ss.__cpsr & 0xf0000000u;
    s->fpcr = uc->uc_mcontext->__ns.__fpcr; s->fpsr = uc->uc_mcontext->__ns.__fpsr;
    for (int i = 0; i < 32; i++) memcpy(s->v[i], &uc->uc_mcontext->__ns.__v[i], 16);
}
static void uc_set(ucontext_t *uc, const a64_state *s) {
    for (int i = 0; i < 29; i++) uc->uc_mcontext->__ss.__x[i] = s->x[i];
    uc->uc_mcontext->__ss.__fp = s->x[29]; uc->uc_mcontext->__ss.__lr = s->x[30]; uc->uc_mcontext->__ss.__sp = s->x[31]; uc->uc_mcontext->__ss.__pc = s->pc;
    uc->uc_mcontext->__ss.__cpsr = (uc->uc_mcontext->__ss.__cpsr & 0x0fffffffu) | (s->nzcv & 0xf0000000u);
    uc->uc_mcontext->__ns.__fpcr = s->fpcr; uc->uc_mcontext->__ns.__fpsr = s->fpsr;
    for (int i = 0; i < 32; i++) memcpy(&uc->uc_mcontext->__ns.__v[i], s->v[i], 16);
}
static void uc_call(ucontext_t *uc, uint64_t fn, uint64_t sp, uint64_t x0) { uc->uc_mcontext->__ss.__sp = sp; uc->uc_mcontext->__ss.__x[0] = x0; uc->uc_mcontext->__ss.__lr = 0; uc->uc_mcontext->__ss.__pc = fn; }
static uint64_t uc_x0(ucontext_t *uc) { return uc->uc_mcontext->__ss.__x[0]; }
#else
#include <asm/sigcontext.h>
static struct fpsimd_context *uc_fp(ucontext_t *uc) {
    for (uint8_t *p = (uint8_t *)uc->uc_mcontext.__reserved; p < (uint8_t *)uc->uc_mcontext.__reserved + sizeof uc->uc_mcontext.__reserved; ) {
        struct _aarch64_ctx *h = (struct _aarch64_ctx *)p; if (!h->magic || !h->size) break;
        if (h->magic == FPSIMD_MAGIC) return (struct fpsimd_context *)p; p += h->size;
    }
    return NULL;
}
static uint64_t uc_pc(ucontext_t *uc) { return uc->uc_mcontext.pc; }
static void uc_get(ucontext_t *uc, a64_state *s) {
    for (int i = 0; i < 31; i++) s->x[i] = uc->uc_mcontext.regs[i];
    s->x[31] = uc->uc_mcontext.sp; s->pc = uc->uc_mcontext.pc; s->nzcv = (uint32_t)uc->uc_mcontext.pstate & 0xf0000000u;
    struct fpsimd_context *f = uc_fp(uc); if (f) { s->fpcr = f->fpcr; s->fpsr = f->fpsr; for (int i = 0; i < 32; i++) memcpy(s->v[i], &f->vregs[i], 16); }
}
static void uc_set(ucontext_t *uc, const a64_state *s) {
    for (int i = 0; i < 31; i++) uc->uc_mcontext.regs[i] = s->x[i];
    uc->uc_mcontext.sp = s->x[31]; uc->uc_mcontext.pc = s->pc; uc->uc_mcontext.pstate = (uc->uc_mcontext.pstate & 0x0fffffffu) | (s->nzcv & 0xf0000000u);
    struct fpsimd_context *f = uc_fp(uc); if (f) { f->fpcr = s->fpcr; f->fpsr = s->fpsr; for (int i = 0; i < 32; i++) memcpy(&f->vregs[i], s->v[i], 16); }
}
static void uc_call(ucontext_t *uc, uint64_t fn, uint64_t sp, uint64_t x0) { uc->uc_mcontext.sp = sp; uc->uc_mcontext.regs[0] = x0; uc->uc_mcontext.regs[30] = 0; uc->uc_mcontext.pc = fn; }
static uint64_t uc_x0(ucontext_t *uc) { return uc->uc_mcontext.regs[0]; }
#endif

static int on_fault(void *addr, int is_write, void *uc_) {
    (void)is_write;
    ucontext_t *uc = uc_; uint64_t pc = uc_pc(uc);
    if (pc < g_lo || pc >= g_hi || (uint64_t)addr != pc) return 0;   // only an instruction fetch from the code memory
    pthread_t me = pthread_self(); ictx *c = NULL; int n = atomic_load(&g_nctx);
    for (int k = 0; k < n && k < NCTX; k++) if (atomic_load(&g_ctx[k].owner) == me) { c = &g_ctx[k]; break; }
    if (!c) { int k = atomic_fetch_add(&g_nctx, 1); if (k >= NCTX) return 0; c = &g_ctx[k]; atomic_store(&c->owner, me); }
    static _Atomic int said;   // async-signal-safe: written straight to the log, so a run that dies right after still shows that the hand-over began
    if (!atomic_exchange(&said, 1)) { static const char m[] = "[dm] jit interp: the game branched into the plugin's code; the fault reached the interpreter's hand-over\n"; if (write(2, m, sizeof m - 1) < 0) {} }
    uc_get(uc, &c->st);
    // Resume in interp_entry, below the code's stack (it has no red zone to keep, but leave room anyway)
    uc_call(uc, (uint64_t)(uintptr_t)interp_entry, (c->st.x[31] - 512) & ~15ull, (uint64_t)c);
    return 1;
}

static int on_trap(ucontext_t *uc) {
    if (*(const uint32_t *)uc_pc(uc) != EXIT_BRK) return 0;
    ictx *c = (ictx *)uc_x0(uc);
    uc_set(uc, &c->st);
    return 1;
}

static void interp_exit(ictx *c) { __asm__ volatile("mov x0, %0\n .inst 0xd420d420" :: "r"(c) : "x0", "memory"); }

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void interp_entry(ictx *c) {
    uint64_t n = 0, k = atomic_fetch_add(&g_entries, 1) + 1, all = 0, t0 = now_ms();
    if (k == 1) LOG("jit interp: the game runs the plugin's code for the first time (code memory +%#llx): interpreting it from now on, slowly", (unsigned long long)(c->st.pc - g_lo));
    int rc;
    for (;;) {   // in slices, so a long stay in the code (the emulated game's own loop) still reports its progress
        rc = a64_run(&c->st, g_lo, g_hi, 200000000ull, &n); all += n; atomic_fetch_add(&g_steps, n);
        if (rc != A64_LIMIT) break;
        uint64_t ms = now_ms() - t0;
        LOG("jit interp: %llu million instructions in this stay (%.0f million a second), at code memory +%#llx", (unsigned long long)(all / 1000000), ms ? all / 1000.0 / ms : 0.0, (unsigned long long)(c->st.pc - g_lo));
    }
    n = all;
    c->runs++; c->steps += n; uint64_t tot = atomic_load(&g_steps);
    if (k <= 4 || !(k & (k - 1))) LOG("jit interp: entry %llu, %llu instructions interpreted in all (this thread: %llu entries)", (unsigned long long)k, (unsigned long long)tot, (unsigned long long)c->runs);
    if (rc == A64_UNSUPPORTED) {
        uint32_t w = *(const uint32_t *)c->st.pc;
        LOG("[RED] jit interp: instruction %08x at code memory +%#llx is not implemented yet (send log.txt to have it added)", w, (unsigned long long)(c->st.pc - g_lo));
        die("jit interp: unimplemented instruction %08x", w);
    }
    interp_exit(c);
    __builtin_unreachable();
}

// The plugin's new code, checked before it runs: every instruction the interpreter lacks, logged once per word (a whole list in one run instead of one per run)
void dm_jit_interp_census(const uint8_t *code, uint64_t size, uint64_t off) {
    static uint32_t seen[256]; static _Atomic int nseen;
    for (uint64_t k = 0; k + 4 <= size; k += 4) {
        uint32_t w; memcpy(&w, code + k, 4);
        if (a64_supported(w)) continue;
        int dup = 0, n = atomic_load(&nseen); for (int j = 0; j < n && j < 256; j++) if (seen[j] == w) { dup = 1; break; }
        if (dup) continue;
        int j = atomic_fetch_add(&nseen, 1);
        if (j < 256) { seen[j] = w; LOG("[jit interp] not implemented: %08x (code memory +%#llx)", w, (unsigned long long)(off + k)); }
    }
}

void dm_jit_interp_install(uint64_t lo, uint64_t size) {
    g_lo = lo; g_hi = lo + size;
    static int once; if (once++) return;
    dm_fault_hook_register(on_fault);
    crash_set_trap_hook(on_trap);
    LOG("jit interp: the plugin's code memory %#llx + %#llx is read-write only; its code is interpreted (nxnativeios)", (unsigned long long)lo, (unsigned long long)size);
}
#else
void dm_jit_interp_census(const uint8_t *code, uint64_t size, uint64_t off) { (void)code; (void)size; (void)off; }
void dm_jit_interp_install(uint64_t lo, uint64_t size) { (void)lo; (void)size; die("jit interp: AArch64 only"); }
#endif
