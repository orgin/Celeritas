/*
 * xadbudget: the archive sessions of hw/misc/celeritas_xad.c stay within
 * their host memory budget (the 12-13 review found 16 sessions able to
 * hold about 48 GB: 1 GB of output each, input doubling up to 2 GB).
 *
 *   cc -O2 -DCXA_STANDALONE -I include -o xadbudget \
 *      tests/celeritas-xad/xadbudget.c hw/misc/celeritas_xad.c -lz
 *   ./xadbudget
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "hw/misc/celeritas_accel.h"
#include "hw/misc/celeritas_xad.h"

static int fails;

static void expect(bool ok, const char *what)
{
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    fails += !ok;
}

int main(void)
{
    /* 64 MB outputs at most, 256 MB for all sessions together */
#ifdef _WIN32 /* no setenv there */
    _putenv("CELERITAS_XAD_MAXMB=64");
    _putenv("CELERITAS_XAD_BUDGETMB=256");
#else
    setenv("CELERITAS_XAD_MAXMB", "64", 1);
    setenv("CELERITAS_XAD_BUDGETMB", "256", 1);
#endif
    const uint64_t mb = 1u << 20;
    uint32_t id[CXA_SESSIONS];
    int opened = 0;
    for (int i = 0; i < CXA_SESSIONS; i++) {
        id[i] = cxa_open(1, CA_XM_DEFLATE, 0, 64 * mb);
        opened += id[i] != 0;
    }
    expect(opened == 4, "16 sessions of 64 MB: only 4 fit in 256 MB");
    expect(cxa_open(1, CA_XM_DEFLATE, 0, 65 * mb) == 0, "an output past the largest is refused");

    /* input: at most twice the output plus 64 KB */
    for (int i = 0; i < CXA_SESSIONS; i++) {
        cxa_close(id[i]);
    }
    uint32_t s = cxa_open(1, CA_XM_DEFLATE, 0, 1000);
    static uint8_t chunk[64 << 10];
    expect(s && cxa_feed(s, chunk, sizeof chunk) == 0, "64 KB of input for 1000 bytes of output");
    expect(s && cxa_feed(s, chunk, 2000) == 0, "plus twice the output");
    expect(s && cxa_feed(s, chunk, 1) != 0, "one byte more is refused");
    cxa_close(s);

    /* input counts against the budget too */
    uint32_t a = cxa_open(1, CA_XM_DEFLATE, 0, 64 * mb), b = cxa_open(1, CA_XM_DEFLATE, 0, 64 * mb);
    uint32_t c = cxa_open(1, CA_XM_DEFLATE, 0, 64 * mb);
    uint8_t *big = calloc(1, 8 * mb);
    int fed = 0;
    for (int i = 0; i < 64 && cxa_feed(c, big, 8 * mb) == 0; i++) {
        fed++;
    }
    printf("     (%d x 8 MB fed)\n", fed);
    expect(a && b && c && fed >= 6 && fed < 9, "input stops at the budget (64 MB of 256 left)");
    cxa_close(a);
    cxa_close(b);
    expect(cxa_feed(c, big, 8 * mb) == 0, "closing sessions gives their memory back");
    cxa_close(c);
    free(big);

    /* everything closed: the whole budget is free again */
    opened = 0;
    for (int i = 0; i < 4; i++) {
        id[i] = cxa_open(2, CA_XM_LHA, 16, 64 * mb);
        opened += id[i] != 0;
    }
    expect(opened == 4, "after closing, the budget is whole again");
    cxa_reset();

    /* an id kept across a reset (loadvm, a warm reboot) names no new
       session, though the new one has the same slot */
    uint32_t old = cxa_open(2, CA_XM_DEFLATE, 0, mb);
    uint8_t byte = 0;
    cxa_reset();
    uint32_t nw = cxa_open(2, CA_XM_DEFLATE, 0, mb);
    expect(old && nw && old != nw && cxa_feed(old, &byte, 1) != 0 && cxa_feed(nw, &byte, 1) == 0,
           "a session id from before a reset names no new session");
    cxa_reset();
    printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
    return fails != 0;
}
