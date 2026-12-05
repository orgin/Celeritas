/*
 * crpair.c: TCG plugin, dynamic PowerPC (32-bit, G3/G4) instruction-class
 * counts for the CR/XER upper bound, cmp->bc fusion candidates, translation
 * statistics (fresh / re-translated same bytes / changed bytes) and AltiVec
 * classes.
 *
 * Build: gcc -O2 -shared -fPIC -I<qemu>/include/plugins $(pkg-config --cflags glib-2.0) \
 *        crpair.c -o libcrpair.so $(pkg-config --libs glib-2.0)
 * Run:   qemu-system-ppc ... -plugin ./libcrpair.so,out=FILE,flag=FILE
 * Touch FLAG: a snapshot line of all cumulative counters is appended to OUT
 * (and FLAG removed). Also at exit.
 *
 * Fusion analysis (per CR field, at run time): a "pair" is a compare (or a
 * record form, for CR0) immediately followed in the same TB by a conditional
 * branch reading that field. After the branch, the field is "pending" until
 * the next instruction that reads it (pair not fusable without keeping the
 * CR value) or fully overwrites it (fusable: the CR value was dead).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

enum {
    C_TOTAL, C_LDST, C_CMP, C_CMP_BC, C_RC, C_RC_BC, C_STWCX, C_BC_COND, C_BC_UNCOND,
    C_MFCR, C_MTCRF, C_MCRF, C_CRLOG, C_CA_PROD, C_CA_CONS, C_OE, C_XER_SPR, C_FP_RC,
    C_AV, C_AV_FLOAT, C_AV_EST, C_AV_PERM, C_AV_LDST, C_AV_INT,
    NC
};
static const char *cname[NC] = {
    "total", "ldst", "cmp", "cmp_bc", "rc", "rc_bc", "stwcx", "bc_cond", "bc_uncond",
    "mfcr", "mtcrf", "mcrf", "crlogic", "ca_prod", "ca_cons", "oe", "xer_spr", "fp_rc",
    "av", "av_float", "av_est", "av_perm", "av_ldst", "av_int",
};

static struct qemu_plugin_scoreboard *sb;
static qemu_plugin_u64 cnt[NC];
static char *out_path, *flag_path;

/* run-time fusion state (one vCPU) */
enum { P_NONE, P_CMP, P_RC };
static uint8_t pending[8];
static uint64_t fus_clean[3], fus_read[3], fus_read_by[3][4];
enum { R_BC, R_MFCR, R_CRLOG, R_OTHER };

/* translation statistics */
static GHashTable *seen;           /* vaddr -> bytes hash */
static uint64_t tr_fresh, tr_same, tr_changed, tr_insns_fresh, tr_insns_re;
static uint64_t ticks;
static GMutex lock;

/* per-instruction info for the callbacks */
typedef struct {
    uint8_t wmask;     /* CR fields fully written */
    uint8_t rmask;     /* CR fields read (partial writes count as reads) */
    uint8_t rkind;
    uint8_t pair;      /* P_CMP/P_RC: this is the bc of a pair */
    uint8_t pfield;
} Info;

static void snapshot(const char *why)
{
    FILE *f = fopen(out_path, "a");
    if (!f) {
        return;
    }
    fprintf(f, "snap %s", why);
    for (int i = 0; i < NC; i++) {
        fprintf(f, " %s=%" PRIu64, cname[i], qemu_plugin_u64_sum(cnt[i]));
    }
    const char *pn[3] = {"", "cmp", "rc"};
    for (int p = 1; p < 3; p++) {
        fprintf(f, " %s_dead=%" PRIu64 " %s_read=%" PRIu64 " %s_read_bc=%" PRIu64
                " %s_read_mfcr=%" PRIu64 " %s_read_crlog=%" PRIu64 " %s_read_other=%" PRIu64,
                pn[p], fus_clean[p], pn[p], fus_read[p], pn[p], fus_read_by[p][R_BC],
                pn[p], fus_read_by[p][R_MFCR], pn[p], fus_read_by[p][R_CRLOG], pn[p], fus_read_by[p][R_OTHER]);
    }
    fprintf(f, " tb_fresh=%" PRIu64 " tb_retrans_same=%" PRIu64 " tb_retrans_changed=%" PRIu64
            " insns_fresh=%" PRIu64 " insns_retrans=%" PRIu64 "\n",
            tr_fresh, tr_same, tr_changed, tr_insns_fresh, tr_insns_re);
    fclose(f);
}

static void check_flag(void)
{
    if (flag_path && access(flag_path, F_OK) == 0) {
        unlink(flag_path);
        snapshot("flag");
    }
}

static void insn_cb(unsigned int vcpu, void *ud)
{
    const Info *in = ud;
    for (int f = 0; f < 8; f++) {
        uint8_t b = 1 << f;
        if (!pending[f] || !((in->rmask | in->wmask) & b)) {
            continue;
        }
        int p = pending[f];
        if (in->rmask & b) {
            fus_read[p]++;
            fus_read_by[p][in->rkind]++;
        } else {
            fus_clean[p]++;
        }
        pending[f] = P_NONE;
    }
    if (in->pair) {
        pending[in->pfield] = in->pair;
    }
    if ((++ticks & 0xfffff) == 0) {
        check_flag();
    }
}

static int is_ldst(uint32_t w)
{
    uint32_t op = w >> 26, xo = (w >> 1) & 0x3ff;
    if (op >= 32 && op <= 55) {
        return 1;
    }
    if (op == 46 || op == 47) {
        return 1;
    }
    if (op == 31) {
        switch (xo) {
        case 20: case 23: case 55: case 87: case 119: case 150: case 151: case 183:
        case 215: case 247: case 279: case 311: case 343: case 375: case 407: case 439:
        case 534: case 535: case 567: case 597: case 599: case 631: case 662: case 663:
        case 695: case 725: case 727: case 759: case 790: case 918: case 983: case 1014:
            return 1;
        }
    }
    return 0;
}

static void classify(uint32_t w, uint32_t prev, int has_prev, Info *in, int *cls, int *ncls)
{
    uint32_t op = w >> 26, xo = (w >> 1) & 0x3ff, xo9 = (w >> 1) & 0x1ff, rc = w & 1;
    memset(in, 0, sizeof(*in));
    in->rkind = R_OTHER;
#define ADD(c) (cls[(*ncls)++] = (c))
    if (is_ldst(w)) {
        ADD(C_LDST);
    }
    /* compares */
    if (op == 11 || op == 10 || (op == 31 && (xo == 0 || xo == 32))) {
        ADD(C_CMP);
        in->wmask |= 1 << ((w >> 23) & 7);
    }
    /* conditional branches */
    if (op == 16 || (op == 19 && (xo == 16 || xo == 528))) {
        uint32_t bo = (w >> 21) & 31, bi = (w >> 16) & 31;
        if (!(bo & 0x10)) {
            ADD(C_BC_COND);
            in->rmask |= 1 << (bi >> 2);
            in->rkind = R_BC;
            if (has_prev) {
                uint32_t pop = prev >> 26, pxo = (prev >> 1) & 0x3ff;
                int pcmp = pop == 11 || pop == 10 || (pop == 31 && (pxo == 0 || pxo == 32));
                if (pcmp && ((prev >> 23) & 7) == (bi >> 2)) {
                    ADD(C_CMP_BC);
                    in->pair = P_CMP;
                    in->pfield = bi >> 2;
                } else if ((bi >> 2) == 0 && (prev & 1) &&
                           (pop == 31 || pop == 20 || pop == 21 || pop == 23) &&
                           !(pop == 31 && pxo == 150)) {
                    ADD(C_RC_BC);
                    in->pair = P_RC;
                    in->pfield = 0;
                } else if ((bi >> 2) == 0 && (pop == 28 || pop == 29 || pop == 13)) {
                    ADD(C_RC_BC);
                    in->pair = P_RC;
                    in->pfield = 0;
                }
            }
        } else {
            ADD(C_BC_UNCOND);
        }
    }
    /* record forms writing CR0 */
    if (op == 28 || op == 29 || op == 13 || ((op == 20 || op == 21 || op == 23) && rc)) {
        ADD(C_RC);
        in->wmask |= 1;
    } else if (op == 31 && rc) {
        if (xo == 150) {
            ADD(C_STWCX);
        } else {
            ADD(C_RC);
        }
        in->wmask |= 1;
    } else if ((op == 59 || op == 63) && rc) {
        ADD(C_FP_RC);
        in->wmask |= 2;
    }
    if (op == 31 && xo == 19) {                 /* mfcr / mfocrf */
        ADD(C_MFCR);
        in->rmask = 0xff;
        in->rkind = R_MFCR;
    }
    if (op == 31 && xo == 144) {                /* mtcrf: FXM fields fully written */
        uint32_t fxm = (w >> 12) & 0xff;
        ADD(C_MTCRF);
        for (int f = 0; f < 8; f++) {
            if (fxm & (0x80 >> f)) {
                in->wmask |= 1 << f;
            }
        }
    }
    if (op == 31 && xo == 512) {                /* mcrxr */
        in->wmask |= 1 << ((w >> 23) & 7);
    }
    if (op == 19 && xo == 0) {                  /* mcrf */
        ADD(C_MCRF);
        in->rmask |= 1 << ((w >> 18) & 7);
        in->rkind = R_CRLOG;
        in->wmask |= 1 << ((w >> 23) & 7);
    }
    if (op == 19 && (xo == 33 || xo == 129 || xo == 193 || xo == 225 || xo == 257 ||
                     xo == 289 || xo == 417 || xo == 449)) {
        uint32_t bt = (w >> 21) & 31, ba = (w >> 16) & 31, bb = (w >> 11) & 31;
        ADD(C_CRLOG);
        in->rmask |= (1 << (ba >> 2)) | (1 << (bb >> 2)) | (1 << (bt >> 2));
        in->rkind = R_CRLOG;
    }
    if (op == 63 && xo == 0x40) {               /* mcrfs */
        in->wmask |= 1 << ((w >> 23) & 7);
    }
    if (op == 63 && (xo == 0 || xo == 32)) {    /* fcmpu/fcmpo */
        ADD(C_CMP);
        in->wmask |= 1 << ((w >> 23) & 7);
    }
    /* XER */
    if (op == 12 || op == 13 || op == 8 ||
        (op == 31 && (xo9 == 10 || xo9 == 138 || xo9 == 8 || xo9 == 136 || xo9 == 202 ||
                      xo9 == 234 || xo9 == 200 || xo9 == 232 || xo == 824 || xo == 792))) {
        ADD(C_CA_PROD);
    }
    if (op == 31 && (xo9 == 138 || xo9 == 136 || xo9 == 202 || xo9 == 234 || xo9 == 200 || xo9 == 232)) {
        ADD(C_CA_CONS);
    }
    if (op == 31 && ((w >> 10) & 1) &&
        (xo9 == 266 || xo9 == 10 || xo9 == 138 || xo9 == 40 || xo9 == 8 || xo9 == 136 ||
         xo9 == 104 || xo9 == 202 || xo9 == 234 || xo9 == 200 || xo9 == 232 || xo9 == 235 ||
         xo9 == 491 || xo9 == 459)) {
        ADD(C_OE);
    }
    if (op == 31 && (xo == 339 || xo == 467)) {
        uint32_t spr = (((w >> 11) & 31) << 5) | ((w >> 16) & 31);
        if (spr == 1) {
            ADD(C_XER_SPR);
        }
    }
    /* AltiVec */
    if (op == 4) {
        uint32_t va = w & 0x3f, vx = w & 0x7ff;
        ADD(C_AV);
        if (va == 46 || va == 47) {             /* vmaddfp, vnmsubfp */
            ADD(C_AV_FLOAT);
        } else if (va == 43 || va == 44) {      /* vperm, vsldoi */
            ADD(C_AV_PERM);
        } else if (vx == 10 || vx == 74 || vx == 1034 || vx == 1098 || vx == 778 || vx == 842 ||
                   vx == 522 || vx == 586 || vx == 650 || vx == 714 || vx == 906 || vx == 970 ||
                   vx == 394 || vx == 458 || (vx & 0x3ff) == 198 || (vx & 0x3ff) == 454 ||
                   (vx & 0x3ff) == 710 || (vx & 0x3ff) == 966) {
            /* vaddfp vsubfp vmaxfp vminfp vctuxs vctsxs vrfin vrfiz vrfip vrfim
               vcfux vcfsx vexptefp vlogefp vcmp*fp */
            ADD(C_AV_FLOAT);
        } else if (vx == 266 || vx == 330) {    /* vrefp, vrsqrtefp */
            ADD(C_AV_FLOAT);
            ADD(C_AV_EST);
        } else {
            ADD(C_AV_INT);
        }
        if ((w & 0x400) && ((w & 0x3ff) == 6 || (w & 0x3ff) == 70 || (w & 0x3ff) == 134 ||
                            (w & 0x3ff) == 198 || (w & 0x3ff) == 454 || (w & 0x3ff) == 710 ||
                            (w & 0x3ff) == 966 || (w & 0x3ff) == 518 || (w & 0x3ff) == 582 ||
                            (w & 0x3ff) == 646 || (w & 0x3ff) == 774 || (w & 0x3ff) == 838 ||
                            (w & 0x3ff) == 902)) {
            in->wmask |= 1 << 6;                /* vcmp*. write CR6 */
        }
    }
    if (op == 31 && (xo == 7 || xo == 39 || xo == 71 || xo == 103 || xo == 359 ||
                     xo == 135 || xo == 167 || xo == 199 || xo == 231 || xo == 487 ||
                     xo == 6 || xo == 38)) {    /* lvebx..lvxl, stvebx..stvxl, lvsl, lvsr */
        ADD(C_AV);
        ADD(C_AV_LDST);
    }
#undef ADD
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    uint64_t pc = qemu_plugin_tb_vaddr(tb);
    uint32_t prev = 0;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint8_t b[4] = {0};
        qemu_plugin_insn_data(insn, b, 4);
        uint32_t w = (b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3];
        h = (h ^ w) * 1099511628211ULL;
        Info in;
        int cls[12], ncls = 0;
        classify(w, prev, i > 0, &in, cls, &ncls);
        qemu_plugin_register_vcpu_insn_exec_inline_per_vcpu(insn, QEMU_PLUGIN_INLINE_ADD_U64, cnt[C_TOTAL], 1);
        for (int c = 0; c < ncls; c++) {
            qemu_plugin_register_vcpu_insn_exec_inline_per_vcpu(insn, QEMU_PLUGIN_INLINE_ADD_U64, cnt[cls[c]], 1);
        }
        if (in.wmask || in.rmask) {
            Info *p = g_new(Info, 1);
            *p = in;
            qemu_plugin_register_vcpu_insn_exec_cb(insn, insn_cb, QEMU_PLUGIN_CB_NO_REGS, p);
        }
        prev = w;
    }
    g_mutex_lock(&lock);
    gpointer old;
    if (g_hash_table_lookup_extended(seen, GSIZE_TO_POINTER(pc), NULL, &old)) {
        if ((uint64_t)GPOINTER_TO_SIZE(old) == h) {
            tr_same++;
        } else {
            tr_changed++;
        }
        tr_insns_re += n;
    } else {
        tr_fresh++;
        tr_insns_fresh += n;
    }
    g_hash_table_insert(seen, GSIZE_TO_POINTER(pc), GSIZE_TO_POINTER(h));
    if ((tr_fresh + tr_same + tr_changed) % 64 == 0) {
        check_flag();
    }
    g_mutex_unlock(&lock);
}

static void at_exit(qemu_plugin_id_t id, void *p)
{
    snapshot("exit");
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "out=")) {
            out_path = g_strdup(argv[i] + 4);
        } else if (g_str_has_prefix(argv[i], "flag=")) {
            flag_path = g_strdup(argv[i] + 5);
        }
    }
    if (!out_path) {
        return -1;
    }
    sb = qemu_plugin_scoreboard_new(sizeof(uint64_t) * NC);
    for (int i = 0; i < NC; i++) {
        cnt[i].score = sb;
        cnt[i].offset = i * sizeof(uint64_t);
    }
    seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
