/*
 * Celeritas: well-known guest routines done by the host.
 *
 * OpenSSL's PowerPC AES block function, its 4-bit GHASH functions and
 * CRYPTO_gcm128_encrypt/decrypt are byte for byte the same in AmiSSL 5
 * (amissl_v362) and 6 (amissl_v41x), apart from relocated addresses. When
 * a translation block starts at one of them and the code matches (masked
 * hash), the translator calls
 * HELPER(cel_func), which does the routine's work on the host and returns 1;
 * the block then returns to LR like the routine's blr. On 0 (memory that is
 * not plain RAM, a host error) the guest's own code runs.
 * CELERITAS_FUNCS=0 turns it off; CELERITAS_FUNCS_STATS=1 prints counts
 * (block starts looked at, candidates, full checks, matches, time) when
 * QEMU exits.
 *
 * Not worth it for short routines: dos.library's FGetC/FPutC fast paths
 * done here (2.12.2026) made icon loading 50% slower; the helper call and
 * its memory probes cost more than the ~20 translated instructions, and
 * the call into the routine and its return stay.
 *
 * Copyright (c) 2026 Celeritas contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "cpu.h"
#include "exec/helper-proto.h"
#include "exec/target_page.h"
#include "accel/tcg/probe.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "hw/misc/celeritas_crypto.h"
#include "celeritas_funcs.h"

static const struct {
    uint32_t first, words;
    uint64_t hash;
} funcs[] = {
    [CEL_FN_AES_ENCRYPT] = { 0x9421ff80, 288, 0x75ef66a3aee8ec0bull },
    [CEL_FN_GCM_GMULT] = { 0x9421ffd0, 103, 0xa109affa16192734ull },
    [CEL_FN_GCM_GHASH] = { 0x9421ffc0, 119, 0x1f4a21b42e26d6a8ull },
    [CEL_FN_GCM_ENC] = { 0x7d800026, 532, 0x7aefac92fbba601dull },
    [CEL_FN_GCM_DEC] = { 0x7d800026, 536, 0xc904a2656e8306adull },
};

static uint32_t mask(uint32_t w)
{
    uint32_t op = w >> 26;
    if (op == 14 || op == 15) {
        return w & 0xffff0000;
    }
    if (op == 18) {
        return w & 0xfc000003;
    }
    return w;
}

static uint64_t code_hash(const uint8_t *b, uint32_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= mask(ldl_be_p(b + 4 * i));
        h *= 0x100000001b3ull;
    }
    return h;
}

/* routines recognised so far, bit (1 << CEL_FN_*): celeritas-accel's
   CA_REG_INFO reports it */
uint32_t celeritas_funcs_found;

/* CELERITAS_FUNCS_STATS=1: counts printed when QEMU exits */
static struct {
    bool on;
    uint64_t calls, candidates, cached_no, full, matches, ns;
} fst;

static void fst_dump(void)
{
    fprintf(stderr, "celeritas funcs: %" PRIu64 " block starts, %" PRIu64 " candidates, %" PRIu64
            " known not, %" PRIu64 " full checks, %" PRIu64 " matches, %.1f ms\n",
            fst.calls, fst.candidates, fst.cached_no, fst.full, fst.matches, fst.ns / 1e6);
}

static int func_at(CPUState *cs, target_ulong pc, uint32_t first);

int celeritas_func_at(CPUState *cs, target_ulong pc, uint32_t first)
{
    /* set up once, also when several vCPU threads translate at the same time */
    static gsize on_init;
    static bool on;
    if (g_once_init_enter(&on_init)) {
        const char *e = getenv("CELERITAS_FUNCS");
        on = !(e && *e == '0');
        e = getenv("CELERITAS_FUNCS_STATS");
        if (e && *e == '1') {
            fst.on = true;
            atexit(fst_dump);
        }
        g_once_init_leave(&on_init, 1);
    }
    if (!on) {
        return -1;
    }
    if (!fst.on) {
        return func_at(cs, pc, first);
    }
    int64_t t0 = get_clock();
    fst.calls++;
    int r = func_at(cs, pc, first);
    fst.ns += get_clock() - t0;
    return r;
}

static int func_at(CPUState *cs, target_ulong pc, uint32_t first)
{
    bool candidate = false;
    for (int f = 0; f < CEL_FN_COUNT; f++) {
        candidate |= first == funcs[f].first;
    }
    if (!candidate) {
        return -1;
    }
    fst.candidates++;
    /*
     * Many functions start like these. Addresses already found to be none of
     * them are remembered with a hash of their first 32 bytes: an unchanged
     * start is not read in full again. A match is always checked in full.
     */
    static GHashTable *no;
    static QemuMutex lock;
    static gsize no_init;
    uint8_t head[32];
    if (cpu_memory_rw_debug(cs, pc, head, sizeof head, false)) {
        return -1;
    }
    uint64_t hh = code_hash(head, 8);
    if (g_once_init_enter(&no_init)) {
        qemu_mutex_init(&lock);
        no = g_hash_table_new(g_int64_hash, g_int64_equal);
        g_once_init_leave(&no_init, 1);
    }
    uint64_t k = (uint64_t)pc << 32 ^ hh;
    qemu_mutex_lock(&lock);
    bool known_no = g_hash_table_contains(no, &k);
    qemu_mutex_unlock(&lock);
    if (known_no) {
        fst.cached_no++;
        return -1;
    }
    for (int f = 0; f < CEL_FN_COUNT; f++) {
        if (first != funcs[f].first) {
            continue;
        }
        uint32_t n = funcs[f].words;
        g_autofree uint8_t *b = g_malloc(4 * n);
        if (cpu_memory_rw_debug(cs, pc, b, 4 * n, false)) {
            return -1;
        }
        fst.full++;
        if (code_hash(b, n) == funcs[f].hash) {
            fst.matches++;
            qatomic_or(&celeritas_funcs_found, 1u << f);
            return f;
        }
    }
    qemu_mutex_lock(&lock);
    if (g_hash_table_size(no) < 65536) {
        uint64_t *kp = g_new(uint64_t, 1);
        *kp = k;
        g_hash_table_add(no, kp);
    }
    qemu_mutex_unlock(&lock);
    return -1;
}

/* guest bytes through the soft TLB (plain RAM only) */
static bool gmem(CPUPPCState *env, target_ulong va, uint8_t *buf, uint32_t len, bool is_write)
{
    CPUState *cs = env_cpu(env);
    int mmu_idx = cpu_mmu_index(cs, false);
    size_t page = qemu_target_page_size();
    while (len > 0) {
        uint32_t l = MIN(len, page - (va & (page - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full;
        if (probe_access_full_mmu(env, va, l, is_write ? MMU_DATA_STORE : MMU_DATA_LOAD, mmu_idx, &host,
                                  &full) != 0 || !host) {
            return false;
        }
        if (is_write) {
            memcpy(host, buf, l);
        } else {
            memcpy(buf, host, l);
        }
        va += l;
        buf += l;
        len -= l;
    }
    return true;
}

/* every byte of [va, va+len) can be written (checked before anything is) */
static bool gwritable(CPUPPCState *env, target_ulong va, uint32_t len)
{
    CPUState *cs = env_cpu(env);
    int mmu_idx = cpu_mmu_index(cs, false);
    size_t page = qemu_target_page_size();
    while (len > 0) {
        uint32_t l = MIN(len, page - (va & (page - 1)));
        void *host = NULL;
        CPUTLBEntryFull *full;
        if (probe_access_full_mmu(env, va, l, MMU_DATA_STORE, mmu_idx, &host, &full) != 0 || !host) {
            return false;
        }
        va += l;
        len -= l;
    }
    return true;
}

/* the AES key of an OpenSSL AES_KEY (C schedule: it starts with the raw key on a big-endian CPU) */
static int aes_key(CPUPPCState *env, target_ulong ks, uint8_t key[32])
{
    uint8_t rb[4];
    if (!gmem(env, ks + 240, rb, 4, false)) {
        return 0;
    }
    uint32_t rounds = ldl_be_p(rb);
    int bits = rounds == 10 ? 128 : rounds == 12 ? 192 : rounds == 14 ? 256 : 0;
    return bits && gmem(env, ks, key, bits / 8, false) ? bits : 0;
}

/* CRYPTO_gcm128_encrypt/decrypt(ctx, in, out, len) on the host, when the
   context's block function is the recognised AES_encrypt */
static uint32_t gcm128(CPUPPCState *env, int enc)
{
    uint32_t c = env->gpr[3], in = env->gpr[4], out = env->gpr[5], len = env->gpr[6];
    uint8_t ctx[CCR_GCM128_CTX_SIZE], key[32];
    if (len > (1u << 20) || !gmem(env, c, ctx, sizeof ctx, false)) {
        return 0;
    }
    uint32_t block = ldl_be_p(ctx + 372), ks = ldl_be_p(ctx + 376);
    uint32_t n = funcs[CEL_FN_AES_ENCRYPT].words;
    g_autofree uint8_t *code = g_malloc(4 * n);
    if (!gmem(env, block, code, 4 * n, false) || code_hash(code, n) != funcs[CEL_FN_AES_ENCRYPT].hash) {
        return 0;
    }
    int bits = aes_key(env, ks, key);
    if (!bits || !gwritable(env, c, sizeof ctx) || (len && !gwritable(env, out, len))) {
        return 0;
    }
    g_autofree uint8_t *data = g_malloc(len ? len : 1);
    if (len && !gmem(env, in, data, len, false)) {
        return 0;
    }
    if (ccr_gcm128_crypt(enc, ctx, key, bits, data, data, len) != 0) {
        return 0; /* the guest's own code (ctx and memory untouched) */
    }
    if ((len && !gmem(env, out, data, len, true)) || !gmem(env, c, ctx, sizeof ctx, true)) {
        return 0; /* cannot happen after gwritable() */
    }
    env->gpr[3] = 0;
    return 1;
}

uint32_t HELPER(cel_func)(CPUPPCState *env, uint32_t f)
{
    static const uint8_t zero[16];
    uint8_t a[16], b[16], key[32], H[16], *data;
    uint32_t r3 = env->gpr[3], r4 = env->gpr[4], r5 = env->gpr[5], r6 = env->gpr[6];

    switch (f) {
    case CEL_FN_GCM_ENC:
        return gcm128(env, 1);
    case CEL_FN_GCM_DEC:
        return gcm128(env, 0);
    case CEL_FN_AES_ENCRYPT: { /* AES_encrypt(in, out, key): AES_KEY = rd_key[60], rounds */
        uint8_t rb[4];
        if (!gmem(env, r5 + 240, rb, 4, false)) {
            return 0;
        }
        uint32_t rounds = ldl_be_p(rb);
        int bits = rounds == 10 ? 128 : rounds == 12 ? 192 : rounds == 14 ? 256 : 0;
        /* the output writable first: a write stopping at a page boundary
           would leave half a block for the guest's own routine */
        if (!bits || !gwritable(env, r4, 16) || !gmem(env, r5, key, bits / 8, false) || !gmem(env, r3, a, 16, false) ||
            ccr_aes_block(key, bits, a, b) || !gmem(env, r4, b, 16, true)) {
            return 0;
        }
        return 1;
    }
    case CEL_FN_GCM_GMULT: /* gcm_gmult_4bit(Xi, Htable): H is Htable[8] */
        /* Xi writable first, as above: the guest's routine goes on from
           the Xi it finds when this returns 0 */
        if (!gwritable(env, r3, 16) || !gmem(env, r3, a, 16, false) || !gmem(env, r4 + 8 * 16, H, 16, false)) {
            return 0;
        }
        ccr_ghash(a, H, zero, 16);
        return gmem(env, r3, a, 16, true);
    case CEL_FN_GCM_GHASH: /* gcm_ghash_4bit(Xi, Htable, inp, len) */
        if (r6 % 16 || r6 > (1u << 20) || !gwritable(env, r3, 16) || !gmem(env, r3, a, 16, false) ||
            !gmem(env, r4 + 8 * 16, H, 16, false)) {
            return 0;
        }
        data = g_malloc(r6 ? r6 : 1);
        if (!gmem(env, r5, data, r6, false)) {
            g_free(data);
            return 0;
        }
        ccr_ghash(a, H, data, r6);
        g_free(data);
        return gmem(env, r3, a, 16, true);
    }
    return 0;
}
