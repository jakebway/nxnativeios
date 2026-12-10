// The fault / trap hand-over of hle_jit_interp.c, end to end: generated code in non-executable memory, called natively, calling a native function that calls back into it,
// from several threads at once. Build: aarch64-linux-gnu-gcc -DA64_GLUE_TEST -I.. tests/glue_test.c tests/glue_code.S hle_jit_interp.c a64_interp.c; run under qemu-aarch64
#include "glue_test.h"
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static int (*g_fault)(void *, int, void *); static int (*g_trap)(ucontext_t *);
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc)) { g_fault = fn; }
void crash_set_trap_hook(int (*fn)(ucontext_t *uc)) { g_trap = fn; }
static void on_sig(int sig, siginfo_t *si, void *uc) {
    if (sig == SIGTRAP && g_trap && g_trap(uc)) return;
    if ((sig == SIGSEGV || sig == SIGBUS) && g_fault && g_fault(si->si_addr, 0, uc)) return;
    printf("unhandled signal %d at %p\n", sig, si->si_addr); _exit(3);
}
void dm_jit_interp_install(uint64_t lo, uint64_t size);
extern char code_begin[], code_g[], code_end[];
static uint64_t g_table[2]; typedef long (*fn_t)(long, uint64_t *);
static long native_mul3(long x, uint64_t *t) { return ((long (*)(long))t[1])(x) * 3; }
static uint8_t *g_rx;
static void *worker(void *arg) {
    static __thread char alt[1 << 16]; stack_t ss = {.ss_sp = alt, .ss_size = sizeof alt}; sigaltstack(&ss, NULL);
    long bad = 0;
    for (long i = 0; i < 300; i++) { long x = (long)(intptr_t)arg * 1000 + i, want = ((x + 1) * 3 + 7) * 2, got = ((fn_t)g_rx)(x, g_table); if (got != want) { printf("x=%ld got %ld want %ld\n", x, got, want); bad++; } }
    return (void *)bad;
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_rx = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memcpy(g_rx, code_begin, (size_t)(code_end - code_begin));
    g_table[0] = (uint64_t)native_mul3; g_table[1] = (uint64_t)(g_rx + (code_g - code_begin));
    struct sigaction sa = {.sa_sigaction = on_sig, .sa_flags = SA_SIGINFO | SA_ONSTACK}; sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGTRAP, &sa, 0);
    dm_jit_interp_install((uint64_t)g_rx, 1 << 16);
    pthread_t t[4]; long bad = 0;
    for (long k = 0; k < 4; k++) pthread_create(&t[k], NULL, worker, (void *)k);
    for (int k = 0; k < 4; k++) { void *r; pthread_join(t[k], &r); bad += (long)r; }
    printf(bad ? "FAIL %ld\n" : "ok: 1200 calls through interpreted code, each with a native call back into it\n", bad);
    return bad != 0;
}
