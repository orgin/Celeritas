/*
 * avbench: AltiVec benchmark and exactness suite for AmigaOS 4 (G4).
 * Shared declarations.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef AVBENCH_H
#define AVBENCH_H

#include <stdint.h>
#include <stddef.h>
#include <altivec.h>

typedef vector unsigned char vu8;
typedef vector signed char vs8;
typedef vector unsigned short vu16;
typedef vector signed short vs16;
typedef vector unsigned int vu32;
typedef vector signed int vs32;
typedef vector bool char vb8;
typedef vector bool short vb16;
typedef vector bool int vb32;
typedef vector float vf;

/* FNV-1a over 32-bit words (64-bit state) */
#define FNV_INIT 0xcbf29ce484222325ULL
static inline uint64_t fnv_word(uint64_t h, uint32_t w)
{
    h ^= w;
    return h * 0x100000001b3ULL;
}
uint64_t fnv_buf(uint64_t h, const void *p, size_t n);

/* 16-byte aligned memory, never freed before exit */
void *av_alloc(size_t n);

/* deterministic pseudo-random numbers */
uint32_t av_rand(void);
void av_srand(uint32_t s);

/* VSCR access */
static inline void vscr_set(uint32_t v)
{
    vu32 t = (vu32){0, 0, 0, v};
    __asm__ volatile("mtvscr %0" : : "v"(t));
}
static inline uint32_t vscr_get(void)
{
    vu32 t;
    __asm__ volatile("mfvscr %0" : "=v"(t));
    return t[3];
}
#define VSCR_NJ 0x00010000u
#define VSCR_SAT 0x00000001u

int run_bench(int rounds, double scale, const char *only, const char *logname);
int run_exact(const char *only, int verbose);

#endif
