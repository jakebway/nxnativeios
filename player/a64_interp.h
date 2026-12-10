// nxnativeios: an AArch64 interpreter for the code a game's nn::jit plugin writes (Super Mario 64 in Super Mario 3D All-Stars).
// iOS runs no code made at run time, so on the phone the plugin's code is stepped through here instead of run. Everything else (the game, the plugin itself, the
// helpers the generated code calls) runs natively: a branch out of the plugin's code memory ends a64_run, and a return into it starts it again (hle_jit_interp.c).
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t x[32];          // x0-x30; x[31] is SP (register 31 reads as zero where the instruction says XZR)
    uint64_t pc;
    uint32_t nzcv;           // PSTATE.NZCV in bits 31:28, as in the NZCV register and the signal frame's cpsr
    uint32_t fpcr, fpsr;
    __attribute__((aligned(16))) uint8_t v[32][16];   // v0-v31, little-endian lanes
} a64_state;

enum { A64_LEFT = 0, A64_UNSUPPORTED = 1, A64_LIMIT = 2 };

// Runs from s->pc while it stays in [lo, hi). A64_LEFT: s->pc is outside (a branch out, or a return); A64_UNSUPPORTED: s->pc is an instruction the interpreter does not
// implement (nothing of it was done); A64_LIMIT: max_steps instructions ran (0 = no limit). *steps (if not NULL) gets the count.
int a64_run(a64_state *s, uint64_t lo, uint64_t hi, uint64_t max_steps, uint64_t *steps);
// 1 when the interpreter implements this instruction word (the decoder alone; for a census of new code before it runs)
int a64_supported(uint32_t insn);
