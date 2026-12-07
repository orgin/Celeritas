/* Build: ppc-amigaos-gcc -mcrt=newlib -O1 -o crtest crtest.c (walkero/amigagccondocker:os4-gcc15-3.7.0)
   Run on standard QEMU and on Celeritas (also with CELERITAS_CR_FUSE=0, CELERITAS_SO_FLAG=0
   and -accel tcg,one-insn-per-tb=on): every hash must be the same. */
/* crtest: guest-visible CR/XER after compare/record-form + conditional branch pairs,
   on both branch paths, all CR fields, signed/unsigned, SO clear/set; prints one
   hash per group and a total (compare the output of two emulators). */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

static uint32_t h = 2166136261u;
static unsigned long n;
static int verbose;
static int dump;   /* -x: print every value of the x groups (diff two emulators) */
static void mix(uint32_t v) { for (int i = 0; i < 4; i++) { h ^= (v >> (i * 8)) & 0xff; h *= 16777619u; } n++; if (dump) printf("%lu %08x\n", n, v); }

static const uint32_t vals[] = { 0, 1, 2, 0x7ffffffe, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe, 0xffffffff,
                                 5, 0x8000, 0xffff8000, 0x7fff, 0x12345678, 0xedcba987, 0x10000, 100, 0xffffff9c };
#define NV (sizeof(vals) / sizeof(vals[0]))
static const uint32_t xers[] = { 0, 0x80000000, 0x20000000, 0xc0000000, 0xa0000000 };
static const uint32_t inits[] = { 0x12345678, 0xf0f0f0f0, 0 };

#define STR2(x) #x
#define STR(x) STR2(x)
#define CLOB "cr0", "cr1", "cr2", "cr3", "cr4", "cr5", "cr6", "cr7", "xer", "lr", "ctr", "memory"

/* compare + conditional branch, register form */
#define PAIR(CMP, BR, F) do { uint32_t t, cr, x; \
  asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\t" CMP " " F ",%[a],%[b]\n\t" BR " " F ",1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tmfcr %[cr]\n\tmfxer %[xo]" \
    : [t] "=&r"(t), [cr] "=&r"(cr), [xo] "=&r"(x) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB); \
  mix(t); mix(cr); mix(x); if (verbose) printf("%s %s %s %08x %08x x%08x i%08x -> %u %08x %08x\n", CMP, BR, F, a, b, xer, init, t, cr, x); } while (0)
/* compare with an immediate */
#define PAIRI(CMP, BR, F, IMM) do { uint32_t t, cr, x; \
  asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\t" CMP " " F ",%[a]," STR(IMM) "\n\t" BR " " F ",1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tmfcr %[cr]\n\tmfxer %[xo]" \
    : [t] "=&r"(t), [cr] "=&r"(cr), [xo] "=&r"(x) : [a] "r"(a), [x] "r"(xer), [i] "r"(init) : CLOB); \
  mix(t); mix(cr); mix(x); } while (0)
/* record form + branch on cr0 */
#define REC(OP, BR) do { uint32_t t, cr, x, r; \
  asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\t" OP "\n\t" BR " 0,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tmfcr %[cr]\n\tmfxer %[xo]" \
    : [t] "=&r"(t), [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB); \
  mix(t); mix(cr); mix(x); mix(r); } while (0)
/* compare + bclr (return taken) */
#define PAIRLR(CMP, BR, F) do { uint32_t t, cr, x; \
  asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tli %[t],1\n\tbl 3f\n\tb 4f\n3:\t" CMP " " F ",%[a],%[b]\n\t" BR "lr " F "\n\tli %[t],0\n\tblr\n4:\tmfcr %[cr]\n\tmfxer %[xo]" \
    : [t] "=&r"(t), [cr] "=&r"(cr), [xo] "=&r"(x) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB); \
  mix(t); mix(cr); mix(x); } while (0)
/* compare + bcctr */
#define PAIRCTR(CMP, BR, F) do { uint32_t t, cr, x, r; \
  asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tbl 5f\n5:\tmflr %[r]\n\taddi %[r],%[r],6f-5b\n\tmtctr %[r]\n\t" CMP " " F ",%[a],%[b]\n\t" BR "ctr " F "\n\tli %[t],0\n\tb 7f\n6:\tli %[t],1\n7:\tmfcr %[cr]\n\tmfxer %[xo]" \
    : [t] "=&r"(t), [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&b"(r) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB); \
  mix(t); mix(cr); mix(x); } while (0)

#define ALLBR(M, CMP, F) M(CMP, "blt", F); M(CMP, "bge", F); M(CMP, "bgt", F); M(CMP, "ble", F); M(CMP, "beq", F); M(CMP, "bne", F); M(CMP, "bso", F); M(CMP, "bns", F)
#define ALLBRI(CMP, F, I) PAIRI(CMP, "blt", F, I); PAIRI(CMP, "bge", F, I); PAIRI(CMP, "bgt", F, I); PAIRI(CMP, "ble", F, I); PAIRI(CMP, "beq", F, I); PAIRI(CMP, "bne", F, I)
#define ALLF(M, CMP) ALLBR(M, CMP, "0"); ALLBR(M, CMP, "1"); ALLBR(M, CMP, "2"); ALLBR(M, CMP, "3"); ALLBR(M, CMP, "4"); ALLBR(M, CMP, "5"); ALLBR(M, CMP, "6"); ALLBR(M, CMP, "7")
#define ALLREC(OP) REC(OP, "blt"); REC(OP, "bge"); REC(OP, "bgt"); REC(OP, "ble"); REC(OP, "beq"); REC(OP, "bne"); REC(OP, "bso"); REC(OP, "bns")

static void group(const char *name, void (*fn)(uint32_t, uint32_t, uint32_t, uint32_t))
{
    uint32_t h0 = h; unsigned long n0 = n;
    for (unsigned xi = 0; xi < sizeof(xers) / 4; xi++)
        for (unsigned ii = 0; ii < sizeof(inits) / 4; ii++)
            for (unsigned i = 0; i < NV; i++)
                for (unsigned j = 0; j < NV; j++)
                    fn(vals[i], vals[j], xers[xi], inits[ii]);
    printf("%-8s %8lu cases, hash %08x\n", name, n - n0, h ^ h0);
}

static void g_cmpw(uint32_t a, uint32_t b, uint32_t xer, uint32_t init) { ALLF(PAIR, "cmpw"); }
static void g_cmplw(uint32_t a, uint32_t b, uint32_t xer, uint32_t init) { ALLF(PAIR, "cmplw"); }
static void g_imm(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    (void)b;
    ALLBRI("cmpwi", "0", 0); ALLBRI("cmpwi", "7", -1); ALLBRI("cmpwi", "3", 5); ALLBRI("cmpwi", "6", 0x7fff); ALLBRI("cmpwi", "1", -0x8000);
    ALLBRI("cmplwi", "0", 0); ALLBRI("cmplwi", "7", 1); ALLBRI("cmplwi", "5", 0xffff); ALLBRI("cmplwi", "2", 100);
}
static void g_rec(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    ALLREC("add. %[r],%[a],%[b]"); ALLREC("subf. %[r],%[a],%[b]"); ALLREC("and. %[r],%[a],%[b]"); ALLREC("or. %[r],%[a],%[b]");
    ALLREC("andi. %[r],%[a],0x8001"); ALLREC("rlwinm. %[r],%[a],1,0,30"); ALLREC("srawi. %[r],%[a],3"); ALLREC("neg. %[r],%[a]");
    ALLREC("addo. %[r],%[a],%[b]"); ALLREC("subfo. %[r],%[a],%[b]"); ALLREC("mullwo. %[r],%[a],%[b]"); ALLREC("addc. %[r],%[a],%[b]");
    ALLREC("adde. %[r],%[a],%[b]"); ALLREC("extsh. %[r],%[a]"); ALLREC("mr. %[r],%[a]"); ALLREC("divwo. %[r],%[a],%[b]");
}
static void g_lrctr(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    PAIRLR("cmpw", "blt", "0"); PAIRLR("cmpw", "bge", "7"); PAIRLR("cmplw", "bgt", "1"); PAIRLR("cmplw", "ble", "6");
    PAIRLR("cmpw", "beq", "0"); PAIRLR("cmpw", "bne", "5"); PAIRLR("cmpw", "bso", "0"); PAIRLR("cmpw", "bns", "7");
    PAIRCTR("cmpw", "blt", "0"); PAIRCTR("cmpw", "bge", "7"); PAIRCTR("cmplw", "bgt", "1"); PAIRCTR("cmplw", "ble", "6");
    PAIRCTR("cmpw", "beq", "0"); PAIRCTR("cmpw", "bne", "5"); PAIRCTR("cmpw", "bso", "2"); PAIRCTR("cmpw", "bns", "7");
}
/* SO set inside a block, then compares in the same and the next block */
static void g_so(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    uint32_t cr, x, r;
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tcmpw 7,%[a],%[b]\n\taddo %[r],%[a],%[b]\n\tcmpw 6,%[a],%[b]\n\tbeq 6,1f\n1:\tcmpw 5,%[b],%[a]\n\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB);
    mix(cr); mix(x); mix(r);
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tmcrxr 3\n\tcmpw 4,%[a],%[b]\n\tblt 4,1f\n1:\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB);
    mix(cr); mix(x);
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tdivwo. %[r],%[a],%[b]\n\tbso 0,1f\n1:\tcmpw 1,%[a],%[b]\n\tbgt 1,2f\n2:\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB);
    mix(cr); mix(x); mix(r);
}

/* XER with reserved bits set or cleared (mtxer of junk, as seen in Odyssey: f7f3f7f7) */
static const uint32_t xjunk[] = { 0xf7f3f7f7, 0x77f3f7f7, 0x80000000, 0x20000000, 0x40000000, 0xe000007f,
                                  0x1fffff80, 0xffffffff, 0x9fffff00, 0x00000045, 0xa0f0f0f0 };
static void groupx(const char *name, void (*fn)(uint32_t, uint32_t, uint32_t, uint32_t))
{
    uint32_t h0 = h; unsigned long n0 = n;
    for (unsigned xi = 0; xi < sizeof(xjunk) / 4; xi++)
        for (unsigned ii = 0; ii < sizeof(inits) / 4; ii++)
            for (unsigned i = 0; i < NV; i++)
                for (unsigned j = 0; j < NV; j++)
                    fn(vals[i], vals[j], xjunk[xi], inits[ii]);
    printf("%-8s %8lu cases, hash %08x\n", name, n - n0, h ^ h0);
}
static void g_xcmp(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    ALLBR(PAIR, "cmpw", "0"); ALLBR(PAIR, "cmplw", "7"); ALLBR(PAIR, "cmpw", "3");
}
static void g_xrec(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    ALLREC("add. %[r],%[a],%[b]"); ALLREC("and. %[r],%[a],%[b]"); ALLREC("addo. %[r],%[a],%[b]");
    ALLREC("subfo. %[r],%[a],%[b]"); ALLREC("nego. %[r],%[a]"); ALLREC("mullwo. %[r],%[a],%[b]");
    ALLREC("divwuo. %[r],%[a],%[b]"); ALLREC("addeo. %[r],%[a],%[b]"); ALLREC("addzeo. %[r],%[a]");
}
/* SO set by one mtxer, then cleared by a later mtxer (sticky: only mtxer/mcrxr clear it), mcrxr, record forms */
static void g_xsticky(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    uint32_t cr, x, r, t, z = 0;
    /* junk xer, overflow maybe, then xer = 0 in the same block, compare + bso/bns */
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\taddo. %[r],%[a],%[b]\n\tmtxer %[z]\n\tcmpw 2,%[a],%[b]\n\tbso 2,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tadd. %[r],%[r],%[a]\n\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [z] "r"(z), [i] "r"(init) : CLOB);
    mix(cr); mix(x); mix(r); mix(t);
    /* xer = 0, then junk (SO from bit 31 of junk), compare + bns, record form */
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[z]\n\tcmpw 0,%[a],%[b]\n\tmtxer %[x]\n\tcmplw 4,%[a],%[b]\n\tbns 4,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tor. %[r],%[a],%[b]\n\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [z] "r"(z), [i] "r"(init) : CLOB);
    mix(cr); mix(x); mix(r); mix(t);
    /* junk, mcrxr (clears SO/OV/CA), compare + bso, mfxer */
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n\tcmpw 1,%[a],%[b]\n\tmcrxr 5\n\tcmpw 6,%[a],%[b]\n\tbso 6,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b), [x] "r"(xer), [i] "r"(init) : CLOB);
    mix(cr); mix(x); mix(t);
    /* mfxer / mtxer round trip of the junk value with an addo in between */
    asm volatile("mtxer %[x]\n\taddo %[r],%[a],%[b]\n\tmfxer %[t]\n\tmtxer %[t]\n\tcmpw 0,%[a],%[b]\n\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [r] "=&r"(r), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b), [x] "r"(xer) : CLOB);
    mix(cr); mix(x); mix(r); mix(t);
}
/* across blocks: SO set in the caller, compare + branch in a callee (bl ends the block),
   and a common block entered alternately with SO set and clear */
static uint32_t __attribute__((noinline)) callee(uint32_t a, uint32_t b)
{
    uint32_t cr, t;
    asm volatile("cmpw 3,%[a],%[b]\n\tbso 3,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tcmpw 0,%[a],%[b]\n\tblt 0,3f\n3:\tmfcr %[cr]"
        : [cr] "=&r"(cr), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b) : CLOB);
    return (cr & 0xf00f0000) ^ (t << 31);   /* the fields it sets: cr0, cr3 (others: leftovers of the C code before) */
}
static void g_xtb(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    uint32_t x, z = 0;
    asm volatile("mtxer %0" :: "r"(xer) : "xer");
    mix(callee(a, b));
    asm volatile("mtxer %0" :: "r"(z) : "xer");
    mix(callee(b, a));
    for (int k = 0; k < 6; k++) {
        uint32_t cr, t;
        if (k & 1) {
            asm volatile("mtxer %0" :: "r"(xer) : "xer");
        } else {
            asm volatile("addo %0,%1,%2" : "=r"(t) : "r"(a), "r"(b) : "xer");
        }
        asm volatile("cmpw 7,%[a],%[b]\n\tbso 7,1f\n\tli %[t],0\n\tb 2f\n1:\tli %[t],1\n2:\tmfcr %[cr]"
            : [cr] "=&r"(cr), [t] "=&r"(t) : [a] "r"(a), [b] "r"(b) : CLOB);
        mix(cr & 0xf); mix(t);   /* cr7 only */
    }
    asm volatile("mfxer %0" : "=r"(x));
    mix(x);
}
/* stwcx. copies SO into CR0 */
static void g_xstwcx(uint32_t a, uint32_t b, uint32_t xer, uint32_t init)
{
    static uint32_t word;
    uint32_t cr, x, old;
    (void)b;
    asm volatile("mtcrf 0xff,%[i]\n\tmtxer %[x]\n1:\tlwarx %[o],0,%[p]\n\tstwcx. %[a],0,%[p]\n\tbne- 0,1b\n\tmfcr %[cr]\n\tmfxer %[xo]"
        : [cr] "=&r"(cr), [xo] "=&r"(x), [o] "=&r"(old) : [a] "r"(a), [p] "r"(&word), [x] "r"(xer), [i] "r"(init) : CLOB);
    mix(cr & 0xf0000000); mix(x);
}

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    if (argc > 1 && !strcmp(argv[1], "-x")) {
        dump = 1;
        groupx("xtb", g_xtb);
        groupx("xstwcx", g_xstwcx);
        return 0;
    }
    group("cmpw", g_cmpw);
    group("cmplw", g_cmplw);
    group("imm", g_imm);
    group("record", g_rec);
    group("lr/ctr", g_lrctr);
    group("so", g_so);
    groupx("xcmp", g_xcmp);
    groupx("xrec", g_xrec);
    groupx("xsticky", g_xsticky);
    groupx("xtb", g_xtb);
    groupx("xstwcx", g_xstwcx);
    printf("crtest total %lu cases, hash %08x\n", n, h);
    return 0;
}
