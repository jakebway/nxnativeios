// hle_jit_interp.c built outside the player for player/tests/glue_test.c (Linux, qemu-aarch64): the player's logging and hook registration, here
#pragma once
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#define LOG(...) (printf(__VA_ARGS__), printf("\n"))
#define die(...) do { LOG("FATAL " __VA_ARGS__); abort(); } while (0)
void dm_fault_hook_register(int (*fn)(void *addr, int is_write, void *uc));
void crash_set_trap_hook(int (*fn)(ucontext_t *uc));
