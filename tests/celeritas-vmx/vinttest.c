/*
 * vinttest: host test for Celeritas's AltiVec integer helpers with host
 * vector code (target/ppc/vmx_hostint.c.inc).
 *
 * Every helper runs on the same random and edge-case vectors with the host
 * code on and off (the standard loop); result and VSCR[SAT] must be equal.
 *
 *   sh tests/celeritas-vmx/build.sh BUILD_DIR && ./vinttest [millions] [seed]
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "internal.h"

/* util/qemu-print.c (QEMU 11.2) casts the current monitor; there is none here */
Object *object_dynamic_cast(Object *obj, const char *typename)
{
    return NULL;
}

extern int celeritas_vint_mode;

void ppc_store_vscr(CPUPPCState *env, uint32_t vscr) { abort(); }
uint32_t ppc_get_vscr(CPUPPCState *env) { abort(); }

static uint64_t rs;
static uint64_t rnd(void)
{
    rs ^= rs >> 12;
    rs ^= rs << 25;
    rs ^= rs >> 27;
    return rs * 0x2545F4914F6CDD1DULL;
}

static const uint16_t edge16[] = {
    0, 1, 2, 0x7f, 0x80, 0x81, 0xff, 0x100, 0x3fff, 0x4000, 0x7ffe, 0x7fff,
    0x8000, 0x8001, 0xff00, 0xff7f, 0xff80, 0xfffe, 0xffff, 0x00ff, 0x0101,
};

static void gen(ppc_avr_t *v)
{
    switch (rnd() % 4) {
    case 0:
        for (int i = 0; i < 8; i++) {
            v->u16[i] = edge16[rnd() % ARRAY_SIZE(edge16)];
        }
        break;
    case 1: /* 32-bit edges */
        for (int i = 0; i < 4; i++) {
            static const uint32_t e[] = { 0, 1, 0x7fff, 0x8000, 0xffff, 0x10000,
                0x7fffffff, 0x80000000, 0xffffffff, 0xffff8000, 0xffff7fff,
                0x00008000, 0x0000ffff, 0x00010000, 0xfffeffff };
            v->u32[i] = e[rnd() % ARRAY_SIZE(e)];
        }
        break;
    case 2: /* small values: no saturation */
        for (int i = 0; i < 8; i++) {
            v->s16[i] = (int16_t)(rnd() % 512) - 256;
        }
        break;
    default:
        v->u64[0] = rnd();
        v->u64[1] = rnd();
        break;
    }
}

static CPUPPCState env0;

typedef struct {
    const char *name;
    int kind; /* 0: (r,a,b) 1: (env,r,a,b) 2: (env,r,a,b,c) 3: (r,a,b,c,i32) 4: (r,a,b,c) 5: (r,a,b,i32) */
    void *fn;
} Op;

static const Op ops[] = {
    { "VMULEUB", 0, HELPER(VMULEUB) }, { "VMULOUB", 0, HELPER(VMULOUB) },
    { "VMULESB", 0, HELPER(VMULESB) }, { "VMULOSB", 0, HELPER(VMULOSB) },
    { "VMULEUH", 0, HELPER(VMULEUH) }, { "VMULOUH", 0, HELPER(VMULOUH) },
    { "VMULESH", 0, HELPER(VMULESH) }, { "VMULOSH", 0, HELPER(VMULOSH) },
    { "vmrghb", 0, HELPER(VMRGHB) }, { "vmrglb", 0, HELPER(VMRGLB) },
    { "vmrghh", 0, HELPER(VMRGHH) }, { "vmrglh", 0, HELPER(VMRGLH) },
    { "vmrghw", 0, HELPER(VMRGHW) }, { "vmrglw", 0, HELPER(VMRGLW) },
    { "vpkpx", 0, HELPER(VPKPX) },
    { "vpkshss", 1, HELPER(VPKSHSS) }, { "vpkshus", 1, HELPER(VPKSHUS) },
    { "vpkuhus", 1, HELPER(VPKUHUS) }, { "vpkuhum", 1, HELPER(VPKUHUM) },
    { "vpkswss", 1, HELPER(VPKSWSS) }, { "vpkswus", 1, HELPER(VPKSWUS) },
    { "vpkuwus", 1, HELPER(VPKUWUS) }, { "vpkuwum", 1, HELPER(VPKUWUM) },
    { "VMHADDSHS", 2, HELPER(VMHADDSHS) }, { "VMHRADDSHS", 2, HELPER(VMHRADDSHS) },
    { "VMLADDUHM", 3, HELPER(VMLADDUHM) }, { "VMSUMSHM", 4, HELPER(VMSUMSHM) },
    { "VAVGUB", 5, HELPER(VAVGUB) }, { "VAVGSB", 5, HELPER(VAVGSB) },
    { "VAVGUH", 5, HELPER(VAVGUH) }, { "VAVGSH", 5, HELPER(VAVGSH) },
};

static void run(const Op *o, int mode, const ppc_avr_t *a, const ppc_avr_t *b,
                const ppc_avr_t *c, ppc_avr_t *r, uint64_t *sat)
{
    ppc_avr_t ra = *a, rb = *b, rc = *c;
    celeritas_vint_mode = mode;
    env0.vscr_sat.u64[0] = env0.vscr_sat.u64[1] = 0;
    memset(r, 0x77, 16);
    switch (o->kind) {
    case 0: ((void (*)(ppc_avr_t *, ppc_avr_t *, ppc_avr_t *))o->fn)(r, &ra, &rb); break;
    case 1: ((void (*)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *))o->fn)(&env0, r, &ra, &rb); break;
    case 2: ((void (*)(CPUPPCState *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *))o->fn)(&env0, r, &ra, &rb, &rc); break;
    case 3: ((void (*)(ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, uint32_t))o->fn)(r, &ra, &rb, &rc, 0); break;
    case 4: ((void (*)(ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, ppc_avr_t *))o->fn)(r, &ra, &rb, &rc); break;
    default: ((void (*)(ppc_avr_t *, ppc_avr_t *, ppc_avr_t *, uint32_t))o->fn)(r, &ra, &rb, 0); break;
    }
    *sat = env0.vscr_sat.u64[0] | env0.vscr_sat.u64[1];
}

int main(int argc, char **argv)
{
    uint64_t millions = argc > 1 ? strtoull(argv[1], NULL, 0) : 10;
    rs = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x2545F4914F6CDD1DULL;
    uint64_t n = millions * 1000000, diffs = 0;

    celeritas_vint_mode = -1;
    for (uint64_t k = 0; k < n; k++) {
        const Op *o = &ops[k % ARRAY_SIZE(ops)];
        ppc_avr_t a, b, c, r1, r0;
        uint64_t s1, s0;
        gen(&a);
        gen(&b);
        gen(&c);
        run(o, 1, &a, &b, &c, &r1, &s1);
        run(o, 0, &a, &b, &c, &r0, &s0);
        if ((memcmp(&r1, &r0, 16) || (s1 != 0) != (s0 != 0)) && diffs++ < 20) {
            printf("DIFF %s\n", o->name);
            for (int i = 0; i < 4; i++) {
                printf("  [%d] a %08x b %08x c %08x: host %08x standard %08x\n", i, a.u32[i],
                       b.u32[i], c.u32[i], r1.u32[i], r0.u32[i]);
            }
            printf("  sat %d/%d\n", s1 != 0, s0 != 0);
        }
    }
    printf("vinttest: %" PRIu64 " vectors over %zu helpers, %" PRIu64 " differences\n",
           n, ARRAY_SIZE(ops), diffs);
    return diffs != 0;
}
