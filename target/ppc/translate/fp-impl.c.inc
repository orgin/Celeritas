/*
 * translate-fp.c
 *
 * Standard FPU translation
 */

static inline void gen_reset_fpstatus(void)
{
    gen_helper_reset_fpstatus(tcg_env);
}

static inline void gen_compute_fprf_float64(TCGv_i64 arg)
{
    gen_helper_compute_fprf_float64(tcg_env, arg);
    gen_helper_float_check_status(tcg_env);
}

#if defined(TARGET_PPC64)
static void gen_set_cr1_from_fpscr(DisasContext *ctx)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    tcg_gen_trunc_tl_i32(tmp, cpu_fpscr);
    tcg_gen_shri_i32(cpu_crf[1], tmp, 28);
}
#else
static void gen_set_cr1_from_fpscr(DisasContext *ctx)
{
    tcg_gen_shri_tl(cpu_crf[1], cpu_fpscr, 28);
}
#endif

/*
 * Celeritas: with CELERITAS_HARDFLOAT on, an instruction is one helper that
 * runs it on the host FPU when that is exact (fpu_hardfloat.c.inc), instead
 * of reset/operation/FPRF/status helpers. The helper writes the target FPR.
 */
typedef void hf_helper3(TCGv_ptr, TCGv_i64, TCGv_i64, TCGv_i64, TCGv_i32);
typedef void hf_helper2(TCGv_ptr, TCGv_i64, TCGv_i64, TCGv_i32);
typedef void hf_helper1(TCGv_ptr, TCGv_i64, TCGv_i32);

static inline bool hf_on(void)
{
    return celeritas_hardfloat_mode() != 0;
}

/*
 * Celeritas: out-of-line slow paths (DisasContext.hf_ool). The fast path
 * of an inline operation, lfs or stfs branches to a slow path emitted
 * after the block's end and goes on without a label, so TCG keeps the
 * FPR globals in host registers across instructions (a label would end
 * the extended basic block and drop them). A slow path does its work
 * from env (the branch stored the globals) and continues at the next
 * instruction through a lookup; one that may fault (stfs) runs its
 * instruction again as a one-instruction block instead (helper_HF_STEP).
 */
enum { HF_OOL_ARITH, HF_OOL_LFS, HF_OOL_STEP };

typedef struct HfOolPath {
    TCGLabel *label;
    int kind, opn, frt, fa, fb, fc;
    void *hf;
    target_ulong pc;    /* next instruction; STEP: this instruction */
} HfOolPath;

static __thread GArray *hf_ool_list;

/* the inline operation and its slow path are complete */
#define HF_INLINE_ALL ((TCGLabel *)&hf_ool_list)

static void hf_ool_reset(void)
{
    if (!hf_ool_list) {
        hf_ool_list = g_array_new(false, false, sizeof(HfOolPath));
    }
    g_array_set_size(hf_ool_list, 0);
}

static void hf_ool_add(TCGLabel *l, int kind, int opn, int frt, int fa,
                       int fb, int fc, void *hf, target_ulong pc)
{
    HfOolPath p = { l, kind, opn, frt, fa, fb, fc, hf, pc };

    g_array_append_val(hf_ool_list, p);
}

/*
 * An instruction that writes the FPSCR: the per-TB entry test is unknown
 * again, and with out-of-line paths enabled the block ends so that the
 * next one is looked up with the new FPU state (cs_base bit 1).
 */
static void gen_fpscr_written(void)
{
    DisasContext *ctx = cel_ctx;

    ctx->hf_ok = NULL;
    if (celeritas_hf_ool &&
        (ctx->base.is_jmp == DISAS_NEXT || ctx->base.is_jmp == DISAS_TOO_MANY)) {
        ctx->base.is_jmp = DISAS_CHAIN_UPDATE;
    }
}

/*
 * Celeritas: the lazy path of an arithmetic HF helper as TCG ops on the
 * host FPU (fadd64 & co., tcg-opc.h), where the backend has them. The
 * conditions are those of hf_lz_ok() and the LAZY expression of the helper
 * (fpu_hardfloat.c.inc), with one case left to the helper: a single result
 * whose double is halfway between two singles (it may be exact; a sum of
 * two singles is checked here). The
 * fp_status rounding mode always follows FPSCR[RN] between instructions and
 * fp_status never flushes, so the FPSCR test covers those fields.
 *
 * Emits the fast path, which ends in a branch to the returned label, and
 * leaves the generator at the slow path (the helper call, which the caller
 * emits, then sets the label). Returns NULL when nothing was emitted.
 * Operands: fa, fb, fc as the helper gets them (fc < 0: two operands).
 */
static TCGLabel *gen_hf_inline(int opn, int frt, int fa, int fb, int fc,
                               void *hf, bool rc)
{
    static int ok = -1, fused_ok = -1;
    int base = opn & ~1;
    bool fused, ool;
    bool single = opn & 1, three = fc >= 0;
    TCGLabel *slow, *done;
    TCGv t;
    TCGv_i32 ex;
    TCGv_i64 a, b, c, x, r, e;

    if (ok < 0) {
        ok = tcg_op_supported(INDEX_op_fadd64, TCG_TYPE_I64, 0) &&
             tcg_op_supported(INDEX_op_fmul64, TCG_TYPE_I64, 0) &&
             tcg_op_supported(INDEX_op_fdiv64, TCG_TYPE_I64, 0) &&
             tcg_op_supported(INDEX_op_frsp64, TCG_TYPE_I64, 0);
    }
    if (!ok || !celeritas_hf_inline ||
        (three && !tcg_op_supported(INDEX_op_fma64, TCG_TYPE_I64, 0))) {
        return NULL;
    }
    if (fused_ok < 0) {
        fused_ok = tcg_op_supported(INDEX_op_fsub64, TCG_TYPE_I64, 0) &&
                   tcg_op_supported(INDEX_op_fms64, TCG_TYPE_I64, 0) &&
                   tcg_op_supported(INDEX_op_fnma64, TCG_TYPE_I64, 0) &&
                   tcg_op_supported(INDEX_op_fnms64, TCG_TYPE_I64, 0);
    }
    /*
     * CELERITAS_HF_FUSED (default on): the host's own subtract and fused
     * negate forms instead of sign flips in general registers. Same
     * values: a - b is a + -b, and round to nearest is symmetric, so
     * -(a * c) - b is -(a * c + b) and -(a * c) + b is -(a * c - b) for
     * every result that stays inline (zero and NaN results never do).
     */
    fused = fused_ok && celeritas_hf_fused;
    /* out of line: no label here, the slow path after the block (rc: CR1) */
    ool = cel_ctx->hf_ool && !rc;
    slow = gen_new_label();
    done = gen_new_label();

    /*
     * hf_lz_ok(): no enabled exception, round to nearest, XX and FX set,
     * and no deferred program exception (it stays pending while MSR[FE]
     * is 0). With CELERITAS_HF_TBCHECK (default on) the test is done once
     * per TB into a temp and re-tested by later operations: nothing an
     * arithmetic helper does can make it false (XX and FX are sticky, the
     * enables and RN change only through the FPSCR stores below, which
     * forget the temp, and a deferred program exception needs an enabled
     * exception).
     */
    if (cel_ctx->hf_ool) {
        /*
         * the block was looked up in this state, and the instructions
         * that could change it end their block (gen_fpscr_written)
         */
    } else if (celeritas_hf_tbcheck && cel_ctx->hf_ok) {
        tcg_gen_brcondi_tl(TCG_COND_EQ, cel_ctx->hf_ok, 0, slow);
    } else {
        t = tcg_temp_new();
        tcg_gen_andi_tl(t, cpu_fpscr, FP_ENABLES | FP_RN | FP_XX | FP_FX);
        ex = tcg_temp_new_i32();
        tcg_gen_ld_i32(ex, tcg_env,
                       offsetof(PowerPCCPU, parent_obj.exception_index) -
                       offsetof(PowerPCCPU, env));
        if (celeritas_hf_tbcheck) {
            TCGv exl = tcg_temp_new();

            tcg_gen_setcondi_tl(TCG_COND_EQ, t, t, FP_XX | FP_FX);
            tcg_gen_setcondi_i32(TCG_COND_NE, ex, ex, POWERPC_EXCP_PROGRAM);
            tcg_gen_extu_i32_tl(exl, ex);
            tcg_gen_and_tl(t, t, exl);
            cel_ctx->hf_ok = t;
            tcg_gen_brcondi_tl(TCG_COND_EQ, t, 0, slow);
        } else {
            tcg_gen_brcondi_tl(TCG_COND_NE, t, FP_XX | FP_FX, slow);
            tcg_gen_brcondi_i32(TCG_COND_EQ, ex, POWERPC_EXCP_PROGRAM, slow);
        }
    }

    a = tcg_temp_new_i64();
    b = tcg_temp_new_i64();
    c = three ? tcg_temp_new_i64() : NULL;
    get_fpr(a, fa);
    get_fpr(b, fb);
    if (three) {
        get_fpr(c, fc);
    }

    r = tcg_temp_new_i64();
    x = tcg_temp_new_i64();
    switch (base) {
    case HF_FADD:
        tcg_gen_fadd64(r, a, b);
        break;
    case HF_FSUB:
        if (fused) {
            tcg_gen_fsub64(r, a, b);
            break;
        }
        tcg_gen_xori_i64(x, b, INT64_MIN);
        tcg_gen_fadd64(r, a, x);
        break;
    case HF_FMUL:
        tcg_gen_fmul64(r, a, b);
        break;
    case HF_FDIV:
        tcg_gen_fdiv64(r, a, b);
        break;
    case HF_FMADD:
        tcg_gen_fma64(r, a, b, c);
        break;
    case HF_FNMADD:
        if (fused) {
            tcg_gen_fnms64(r, a, b, c);
        } else {
            tcg_gen_fma64(r, a, b, c);
        }
        break;
    case HF_FMSUB:
    case HF_FNMSUB:
        if (fused) {
            if (base == HF_FMSUB) {
                tcg_gen_fms64(r, a, b, c);
            } else {
                tcg_gen_fnma64(r, a, b, c);
            }
            break;
        }
        tcg_gen_xori_i64(x, c, INT64_MIN);
        tcg_gen_fma64(r, a, b, x);
        break;
    default:
        g_assert_not_reached();
    }

    /* hf_lz_fin() */
    e = tcg_temp_new_i64();
    tcg_gen_extract_i64(e, r, 52, 11);
    if (ool && (base == HF_FMUL || base == HF_FMADD || base == HF_FMSUB)) {
        /*
         * a zero result with a zero factor is exact (hf_lz_mul and
         * hf_lz_madd take it lazily): give it an exponent in range. Out of
         * line only, where a slow path costs a block exit; not for the
         * negated forms, whose fused host forms may differ in a zero's sign.
         */
        TCGv_i64 z = tcg_temp_new_i64(), f = tcg_temp_new_i64();

        tcg_gen_shli_i64(z, a, 1);
        tcg_gen_shli_i64(f, b, 1);
        tcg_gen_umin_i64(f, z, f);
        tcg_gen_shli_i64(z, r, 1);
        tcg_gen_or_i64(z, z, f);
        tcg_gen_movcond_i64(TCG_COND_EQ, e, z, tcg_constant_i64(0),
                            tcg_constant_i64(1023), e);
    }
    if (base == HF_FADD || base == HF_FSUB) {
        /* a zero sum is exact: give it an exponent in range */
        TCGv_i64 z = tcg_temp_new_i64();

        tcg_gen_shli_i64(z, r, 1);
        tcg_gen_movcond_i64(TCG_COND_EQ, e, z, tcg_constant_i64(0),
                            tcg_constant_i64(1023), e);
    }
    if (single) {
        /* 2^-125 <= |r| < 2^127, and not halfway between two singles */
        tcg_gen_subi_i64(e, e, 1023 - 125);
        tcg_gen_brcondi_i64(TCG_COND_GTU, e, 251, slow);
        tcg_gen_andi_i64(e, r, 0x1fffffff);
        if (base == HF_FADD || base == HF_FSUB) {
            /*
             * A halfway sum is right when it is exact, as it is for two
             * operands of 24 significant bits (singles) whose exponents
             * differ by at most 28: the sum fits in 53 bits.
             */
            TCGv_i64 h = tcg_temp_new_i64(), d = tcg_temp_new_i64();

            tcg_gen_setcondi_i64(TCG_COND_EQ, h, e, 0x10000000);
            tcg_gen_or_i64(d, a, b);
            tcg_gen_andi_i64(d, d, 0x1fffffff);
            tcg_gen_setcondi_i64(TCG_COND_NE, d, d, 0);
            tcg_gen_extract_i64(e, a, 52, 11);
            tcg_gen_extract_i64(x, b, 52, 11);
            tcg_gen_sub_i64(e, e, x);
            tcg_gen_addi_i64(e, e, 28);
            tcg_gen_setcondi_i64(TCG_COND_GTU, e, e, 56);
            tcg_gen_or_i64(d, d, e);
            tcg_gen_and_i64(h, h, d);
            tcg_gen_brcondi_i64(TCG_COND_NE, h, 0, slow);
        } else {
            tcg_gen_brcondi_i64(TCG_COND_EQ, e, 0x10000000, slow);
        }
        tcg_gen_frsp64(r, r);
    } else {
        /* normal, not in the smallest binade, finite */
        tcg_gen_subi_i64(e, e, 2);
        tcg_gen_brcondi_i64(TCG_COND_GTU, e, 0x7fe - 2, slow);
    }
    if (!fused && (base == HF_FNMADD || base == HF_FNMSUB)) {
        tcg_gen_xori_i64(r, r, INT64_MIN);
    }

    if (celeritas_hf_inline == 2) {
        gen_helper_HF_ICHK(tcg_env, tcg_constant_i32(opn | 0x100), a, b,
                           three ? c : tcg_constant_i64(0), r);
    }
    /* the result and the lazy record (as helper_HF_* stores them) */
    set_fpr(frt, r);
    tcg_gen_st_i32(tcg_constant_i32(opn + 1), tcg_env,
                   offsetof(CPUPPCState, hf_lz_op));
    tcg_gen_st_i64(a, tcg_env, offsetof(CPUPPCState, hf_lz_in[0]));
    tcg_gen_st_i64(b, tcg_env, offsetof(CPUPPCState, hf_lz_in[1]));
    if (three) {
        /* (a two-operand record never reads its third input) */
        tcg_gen_st_i64(c, tcg_env, offsetof(CPUPPCState, hf_lz_in[2]));
    }
    tcg_gen_st_i64(r, tcg_env, offsetof(CPUPPCState, hf_lz_res));
    if (ool) {
        hf_ool_add(slow, HF_OOL_ARITH, opn, frt, fa, fb, fc, hf,
                   cel_ctx->base.pc_next);
        return HF_INLINE_ALL;
    }
    tcg_gen_br(done);

    gen_set_label(slow);
    if (celeritas_hf_inline == 2) {
        a = tcg_temp_new_i64();
        b = tcg_temp_new_i64();
        c = tcg_temp_new_i64();
        get_fpr(a, fa);
        get_fpr(b, fb);
        if (three) {
            get_fpr(c, fc);
        } else {
            tcg_gen_movi_i64(c, 0);
        }
        gen_helper_HF_ICHK(tcg_env, tcg_constant_i32(opn), a, b, c,
                           tcg_constant_i64(0));
    }
    return done;
}

/***                       Floating-Point arithmetic                       ***/
static bool do_helper_acb(DisasContext *ctx, arg_A *a,
                          void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                         TCGv_i64, TCGv_i64),
                          hf_helper3 *hf, int opn)
{
    TCGv_i64 t0, t1, t2, t3;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    t3 = tcg_temp_new_i64();
    if (hf_on()) {
        TCGLabel *done = gen_hf_inline(opn, a->frt, a->fra, a->frc, a->frb,
                                       hf, a->rc);

        if (done == HF_INLINE_ALL) {
            return true;
        }

        get_fpr(t0, a->fra);
        get_fpr(t1, a->frc);
        get_fpr(t2, a->frb);
        hf(tcg_env, t0, t1, t2, tcg_constant_i32(a->frt));
        if (done) {
            gen_set_label(done);
        }
        if (unlikely(a->rc)) {
            gen_set_cr1_from_fpscr(ctx);
        }
        return true;
    }
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frc);
    get_fpr(t2, a->frb);
    helper(t3, tcg_env, t0, t1, t2);
    set_fpr(a->frt, t3);
    gen_compute_fprf_float64(t3);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_ab(DisasContext *ctx, arg_A_tab *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                        TCGv_i64),
                         hf_helper2 *hf, int opn)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    if (hf_on()) {
        TCGLabel *done = gen_hf_inline(opn, a->frt, a->fra, a->frb, -1,
                                       hf, a->rc);

        if (done == HF_INLINE_ALL) {
            return true;
        }

        get_fpr(t0, a->fra);
        get_fpr(t1, a->frb);
        hf(tcg_env, t0, t1, tcg_constant_i32(a->frt));
        if (done) {
            gen_set_label(done);
        }
        if (unlikely(a->rc)) {
            gen_set_cr1_from_fpscr(ctx);
        }
        return true;
    }
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frb);
    helper(t2, tcg_env, t0, t1);
    set_fpr(a->frt, t2);
    gen_compute_fprf_float64(t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_ac(DisasContext *ctx, arg_A_tac *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64,
                                        TCGv_i64),
                         hf_helper2 *hf, int opn)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    if (hf_on()) {
        TCGLabel *done = gen_hf_inline(opn, a->frt, a->fra, a->frc, -1,
                                       hf, a->rc);

        if (done == HF_INLINE_ALL) {
            return true;
        }

        get_fpr(t0, a->fra);
        get_fpr(t1, a->frc);
        hf(tcg_env, t0, t1, tcg_constant_i32(a->frt));
        if (done) {
            gen_set_label(done);
        }
        if (unlikely(a->rc)) {
            gen_set_cr1_from_fpscr(ctx);
        }
        return true;
    }
    gen_reset_fpstatus();
    get_fpr(t0, a->fra);
    get_fpr(t1, a->frc);
    helper(t2, tcg_env, t0, t1);
    set_fpr(a->frt, t2);
    gen_compute_fprf_float64(t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_round_convert(DisasContext *ctx, arg_X_tb_rc *a,
                             void (*helper)(TCGv_i64, TCGv_env, TCGv_i64),
                             bool set_fprf, hf_helper1 *hf)
{
    TCGv_i64 t0, t1;
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    if (hf && hf_on()) {
        get_fpr(t0, a->rb);
        hf(tcg_env, t0, tcg_constant_i32(a->rt));
        if (unlikely(a->rc)) {
            gen_set_cr1_from_fpscr(ctx);
        }
        return true;
    }
    gen_reset_fpstatus();
    get_fpr(t0, a->rb);
    helper(t1, tcg_env, t0);
    set_fpr(a->rt, t1);
    if (set_fprf) {
        gen_helper_compute_fprf_float64(tcg_env, t1);
    }
    gen_helper_float_check_status(tcg_env);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_bs(DisasContext *ctx, arg_A_tb *a,
                         void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64))
{
    TCGv_i64 t0, t1;
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    gen_reset_fpstatus();
    get_fpr(t0, a->frb);
    helper(t1, tcg_env, t0);
    set_fpr(a->frt, t1);
    gen_compute_fprf_float64(t1);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool trans_FSEL(DisasContext *ctx, arg_A *a)
{
    TCGv_i64 t0, t1, t2;

    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FSEL);
    REQUIRE_FPU(ctx);

    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();

    get_fpr(t0, a->fra);
    get_fpr(t1, a->frb);
    get_fpr(t2, a->frc);

    gen_helper_FSEL(t0, t0, t1, t2);
    set_fpr(a->frt, t0);
    if (a->rc) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool do_helper_fsqrt(DisasContext *ctx, arg_A_tb *a,
                            void (*helper)(TCGv_i64, TCGv_ptr, TCGv_i64))
{
    TCGv_i64 t0, t1;

    REQUIRE_INSNS_FLAGS(ctx, FLOAT_FSQRT);
    REQUIRE_FPU(ctx);

    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();

    gen_reset_fpstatus();
    get_fpr(t0, a->frb);
    helper(t1, tcg_env, t0);
    set_fpr(a->frt, t1);
    gen_compute_fprf_float64(t1);
    if (unlikely(a->rc != 0)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

TRANS(FADD, do_helper_ab, gen_helper_FADD, gen_helper_HF_FADD, HF_FADD);
TRANS(FADDS, do_helper_ab, gen_helper_FADDS, gen_helper_HF_FADDS, HF_FADDS);
TRANS(FSUB, do_helper_ab, gen_helper_FSUB, gen_helper_HF_FSUB, HF_FSUB);
TRANS(FSUBS, do_helper_ab, gen_helper_FSUBS, gen_helper_HF_FSUBS, HF_FSUBS);
TRANS(FDIV, do_helper_ab, gen_helper_FDIV, gen_helper_HF_FDIV, HF_FDIV);
TRANS(FDIVS, do_helper_ab, gen_helper_FDIVS, gen_helper_HF_FDIVS, HF_FDIVS);
TRANS(FMUL, do_helper_ac, gen_helper_FMUL, gen_helper_HF_FMUL, HF_FMUL);
TRANS(FMULS, do_helper_ac, gen_helper_FMULS, gen_helper_HF_FMULS, HF_FMULS);

TRANS(FMADD, do_helper_acb, gen_helper_FMADD, gen_helper_HF_FMADD, HF_FMADD);
TRANS(FMADDS, do_helper_acb, gen_helper_FMADDS, gen_helper_HF_FMADDS, HF_FMADDS);
TRANS(FMSUB, do_helper_acb, gen_helper_FMSUB, gen_helper_HF_FMSUB, HF_FMSUB);
TRANS(FMSUBS, do_helper_acb, gen_helper_FMSUBS, gen_helper_HF_FMSUBS, HF_FMSUBS);

TRANS(FNMADD, do_helper_acb, gen_helper_FNMADD, gen_helper_HF_FNMADD, HF_FNMADD);
TRANS(FNMADDS, do_helper_acb, gen_helper_FNMADDS, gen_helper_HF_FNMADDS, HF_FNMADDS);
TRANS(FNMSUB, do_helper_acb, gen_helper_FNMSUB, gen_helper_HF_FNMSUB, HF_FNMSUB);
TRANS(FNMSUBS, do_helper_acb, gen_helper_FNMSUBS, gen_helper_HF_FNMSUBS, HF_FNMSUBS);

TRANS_FLAGS(FLOAT_EXT, FRE, do_helper_bs, gen_helper_FRE);
TRANS_FLAGS(FLOAT_FRES, FRES, do_helper_bs, gen_helper_FRES);
TRANS_FLAGS(FLOAT_FRSQRTE, FRSQRTE, do_helper_bs, gen_helper_FRSQRTE);
TRANS_FLAGS(FLOAT_FRSQRTES, FRSQRTES, do_helper_bs, gen_helper_FRSQRTES);

TRANS(FSQRT, do_helper_fsqrt, gen_helper_FSQRT);
TRANS(FSQRTS, do_helper_fsqrt, gen_helper_FSQRTS);

/***                     Floating-Point round & convert                    ***/
TRANS_FLAGS(FLOAT, FRSP, do_round_convert, gen_helper_FRSP, true, gen_helper_HF_FRSP);
TRANS_FLAGS(FLOAT_EXT, FRIN, do_round_convert, gen_helper_FRIN, true, NULL);
TRANS_FLAGS(FLOAT_EXT, FRIZ, do_round_convert, gen_helper_FRIZ, true, NULL);
TRANS_FLAGS(FLOAT_EXT, FRIP, do_round_convert, gen_helper_FRIP, true, NULL);
TRANS_FLAGS(FLOAT_EXT, FRIM, do_round_convert, gen_helper_FRIM, true, NULL);

TRANS_FLAGS(FLOAT, FCTIW, do_round_convert, gen_helper_FCTIW, false, gen_helper_HF_FCTIW);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIWU, do_round_convert, gen_helper_FCTIWU, false, NULL);
TRANS_FLAGS(FLOAT, FCTIWZ, do_round_convert, gen_helper_FCTIWZ, false, gen_helper_HF_FCTIWZ);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIWUZ, do_round_convert, gen_helper_FCTIWUZ, false, NULL);

TRANS_FLAGS2(FP_CVT_S64, FCTID, do_round_convert, gen_helper_FCTID, false, NULL);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIDU, do_round_convert, gen_helper_FCTIDU, false, NULL);
TRANS_FLAGS2(FP_CVT_S64, FCTIDZ, do_round_convert, gen_helper_FCTIDZ, false, NULL);
TRANS_FLAGS2(FP_CVT_ISA206, FCTIDUZ, do_round_convert, gen_helper_FCTIDUZ, false, NULL);

TRANS_FLAGS2(FP_CVT_S64, FCFID, do_round_convert, gen_helper_FCFID, true, NULL);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDS, do_round_convert, gen_helper_FCFIDS, false, NULL);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDU, do_round_convert, gen_helper_FCFIDU, false, NULL);
TRANS_FLAGS2(FP_CVT_ISA206, FCFIDUS, do_round_convert, gen_helper_FCFIDUS, false, NULL);

static bool trans_FTDIV(DisasContext *ctx, arg_X_bf *a)
{
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS2(ctx, FP_TST_ISA206);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    gen_helper_FTDIV(cpu_crf[a->bf], t0, t1);
    return true;
}

static bool trans_FTSQRT(DisasContext *ctx, arg_X_bf_b *a)
{
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS2(ctx, FP_TST_ISA206);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    gen_helper_FTSQRT(cpu_crf[a->bf], t0);
    return true;
}

/***                         Floating-Point compare                        ***/
static bool do_helper_cmp(DisasContext *ctx, arg_X_bf *a,
                          void (*helper)(TCGv_env, TCGv_i64, TCGv_i64,
                                         TCGv_i32),
                          hf_helper2 *hf)
{
    TCGv_i32 crf;
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    crf = tcg_constant_i32(a->bf);
    if (hf && hf_on()) {
        get_fpr(t0, a->ra);
        get_fpr(t1, a->rb);
        hf(tcg_env, t0, t1, crf);
        return true;
    }
    gen_reset_fpstatus();
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    helper(tcg_env, t0, t1, crf);
    gen_helper_float_check_status(tcg_env);
    return true;
}

TRANS(FCMPU, do_helper_cmp, gen_helper_FCMPU, gen_helper_HF_FCMPU);
TRANS(FCMPO, do_helper_cmp, gen_helper_FCMPO, NULL);

/***                         Floating-point move                           ***/

/* fmr  - fmr. */
/* XXX: beware that fmr never checks for NaNs nor update FPSCR */
static bool trans_FMR(DisasContext *ctx, arg_FMR *a)
{
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    set_fpr(a->rt, t0);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

/* XXX: beware that f{neg, abs, nabs} never checks for NaNs nor update FPSCR */
static bool do_move_b(DisasContext *ctx, arg_X_tb_rc *a, int64_t val,
                      void (*tcg_op)(TCGv_i64, TCGv_i64, int64_t))
{
    TCGv_i64 t0, t1;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    tcg_op(t1, t0, val);
    set_fpr(a->rt, t1);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

TRANS(FNEG, do_move_b, 1ULL << 63, tcg_gen_xori_i64);
TRANS(FABS, do_move_b, ~(1ULL << 63), tcg_gen_andi_i64);
TRANS(FNABS, do_move_b, 1ULL << 63, tcg_gen_ori_i64);

/* fcpsgn: PowerPC 2.05 specification */
/* XXX: beware that fcpsgn never checks for NaNs nor update FPSCR */
static bool trans_FCPSGN(DisasContext *ctx, arg_FCPSGN *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, ISA205);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t0, a->ra);
    get_fpr(t1, a->rb);
    tcg_gen_deposit_i64(t2, t0, t1, 0, 63);
    set_fpr(a->rt, t2);
    if (unlikely(a->rc)) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool trans_FMRGEW(DisasContext *ctx, arg_FMRGEW *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, VSX207);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_shri_i64(t0, t1, 32);
    get_fpr(t1, a->ra);
    tcg_gen_deposit_i64(t2, t1, t0, 0, 32);
    set_fpr(a->rt, t2);
    return true;
}

static bool trans_FMRGOW(DisasContext *ctx, arg_FMRGOW *a)
{
    TCGv_i64 t0, t1, t2;
    REQUIRE_INSNS_FLAGS2(ctx, VSX207);
    REQUIRE_FPU(ctx);
    t0 = tcg_temp_new_i64();
    t1 = tcg_temp_new_i64();
    t2 = tcg_temp_new_i64();
    get_fpr(t0, a->rb);
    get_fpr(t1, a->ra);
    tcg_gen_deposit_i64(t2, t0, t1, 32, 32);
    set_fpr(a->rt, t2);
    return true;
}

/***                  Floating-Point status & ctrl register                ***/

/* mcrfs */
static void gen_mcrfs(DisasContext *ctx)
{
    TCGv tmp = tcg_temp_new();
    TCGv_i32 tmask;
    TCGv_i64 tnew_fpscr = tcg_temp_new_i64();
    int bfa;
    int nibble;
    int shift;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    if (hf_on()) {
        /* lazy FPSCR: FI/FPRF of the last fast operation */
        gen_helper_HF_SYNC(tcg_env);
    }
    bfa = crfS(ctx->opcode);
    nibble = 7 - bfa;
    shift = 4 * nibble;
    tcg_gen_shri_tl(tmp, cpu_fpscr, shift);
    tcg_gen_trunc_tl_i32(cpu_crf[crfD(ctx->opcode)], tmp);
    tcg_gen_andi_i32(cpu_crf[crfD(ctx->opcode)], cpu_crf[crfD(ctx->opcode)],
                     0xf);
    tcg_gen_extu_tl_i64(tnew_fpscr, cpu_fpscr);
    /* Only the exception bits (including FX) should be cleared if read */
    tcg_gen_andi_i64(tnew_fpscr, tnew_fpscr,
                     ~(MAKE_64BIT_MASK(shift, 4) & FP_EX_CLEAR_BITS));
    /* FEX and VX need to be updated, so don't set fpscr directly */
    tmask = tcg_constant_i32(1 << nibble);
    gen_fpscr_written();
    gen_helper_store_fpscr(tcg_env, tnew_fpscr, tmask);
}

static TCGv_i64 place_from_fpscr(int rt, uint64_t mask)
{
    TCGv_i64 fpscr = tcg_temp_new_i64();
    TCGv_i64 fpscr_masked = tcg_temp_new_i64();

    tcg_gen_extu_tl_i64(fpscr, cpu_fpscr);
    tcg_gen_andi_i64(fpscr_masked, fpscr, mask);
    set_fpr(rt, fpscr_masked);

    return fpscr;
}

static void store_fpscr_masked(TCGv_i64 fpscr, uint64_t clear_mask,
                               TCGv_i64 set_mask, uint32_t store_mask)
{
    TCGv_i64 fpscr_masked = tcg_temp_new_i64();
    TCGv_i32 st_mask = tcg_constant_i32(store_mask);

    tcg_gen_andi_i64(fpscr_masked, fpscr, ~clear_mask);
    tcg_gen_or_i64(fpscr_masked, fpscr_masked, set_mask);
    gen_fpscr_written();
    gen_helper_store_fpscr(tcg_env, fpscr_masked, st_mask);
}

static bool trans_MFFS_ISA207(DisasContext *ctx, arg_X_t_rc *a)
{
    if (!(ctx->insns_flags2 & PPC2_ISA300)) {
        /*
         * Before Power ISA v3.0, MFFS bits 11~15 were reserved, any instruction
         * with OPCD=63 and XO=583 should be decoded as MFFS.
         */
        return trans_MFFS(ctx, a);
    }
    /*
     * For Power ISA v3.0+, return false and let the pattern group
     * select the correct instruction.
     */
    return false;
}

static bool trans_MFFS(DisasContext *ctx, arg_X_t_rc *a)
{
    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    place_from_fpscr(a->rt, UINT64_MAX);
    if (a->rc) {
        gen_set_cr1_from_fpscr(ctx);
    }
    return true;
}

static bool trans_MFFSCE(DisasContext *ctx, arg_X_t *a)
{
    TCGv_i64 fpscr;

    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, UINT64_MAX);
    store_fpscr_masked(fpscr, FP_ENABLES, tcg_constant_i64(0), 0x0003);
    return true;
}

static bool trans_MFFSCRN(DisasContext *ctx, arg_X_tb *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_andi_i64(t1, t1, FP_RN);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_RN, t1, 0x0001);
    return true;
}

static bool trans_MFFSCDRN(DisasContext *ctx, arg_X_tb *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    get_fpr(t1, a->rb);
    tcg_gen_andi_i64(t1, t1, FP_DRN);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_DRN, t1, 0x0100);
    return true;
}

static bool trans_MFFSCRNI(DisasContext *ctx, arg_X_imm2 *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    tcg_gen_movi_i64(t1, a->imm);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_RN, t1, 0x0001);
    return true;
}

static bool trans_MFFSCDRNI(DisasContext *ctx, arg_X_imm3 *a)
{
    TCGv_i64 t1, fpscr;

    REQUIRE_FPU(ctx);

    t1 = tcg_temp_new_i64();
    tcg_gen_movi_i64(t1, (uint64_t)a->imm << FPSCR_DRN0);

    gen_reset_fpstatus();
    fpscr = place_from_fpscr(a->rt, FP_DRN | FP_ENABLES | FP_NI | FP_RN);
    store_fpscr_masked(fpscr, FP_DRN, t1, 0x0100);
    return true;
}

static bool trans_MFFSL(DisasContext *ctx, arg_X_t *a)
{
    REQUIRE_FPU(ctx);

    gen_reset_fpstatus();
    place_from_fpscr(a->rt, FP_DRN | FP_STATUS | FP_ENABLES | FP_NI | FP_RN);
    return true;
}

/* mtfsb0 */
static void gen_mtfsb0(DisasContext *ctx)
{
    uint8_t crb;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    crb = 31 - crbD(ctx->opcode);
    gen_reset_fpstatus();
    if (likely(crb != FPSCR_FEX && crb != FPSCR_VX)) {
        gen_fpscr_written();
        gen_helper_fpscr_clrbit(tcg_env, tcg_constant_i32(crb));
    }
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
}

/* mtfsb1 */
static void gen_mtfsb1(DisasContext *ctx)
{
    uint8_t crb;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    crb = 31 - crbD(ctx->opcode);
    /* XXX: we pretend we can only do IEEE floating-point computations */
    if (likely(crb != FPSCR_FEX && crb != FPSCR_VX && crb != FPSCR_NI)) {
        gen_fpscr_written();
        gen_helper_fpscr_setbit(tcg_env, tcg_constant_i32(crb));
    }
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
}

/* mtfsf */
static void gen_mtfsf(DisasContext *ctx)
{
    TCGv_i32 t0;
    TCGv_i64 t1;
    int flm, l, w;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    flm = FPFLM(ctx->opcode);
    l = FPL(ctx->opcode);
    w = FPW(ctx->opcode);
    if (unlikely(w & !(ctx->insns_flags2 & PPC2_ISA205))) {
        gen_inval_exception(ctx, POWERPC_EXCP_INVAL_INVAL);
        return;
    }
    if (!l) {
        t0 = tcg_constant_i32(flm << (w * 8));
    } else if (ctx->insns_flags2 & PPC2_ISA205) {
        t0 = tcg_constant_i32(0xffff);
    } else {
        t0 = tcg_constant_i32(0xff);
    }
    t1 = tcg_temp_new_i64();
    get_fpr(t1, rB(ctx->opcode));
    gen_fpscr_written();
    gen_helper_store_fpscr(tcg_env, t1, t0);
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
}

/* mtfsfi */
static void gen_mtfsfi(DisasContext *ctx)
{
    int bf, sh, w;
    TCGv_i64 t0;
    TCGv_i32 t1;

    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    w = FPW(ctx->opcode);
    bf = FPBF(ctx->opcode);
    if (unlikely(w & !(ctx->insns_flags2 & PPC2_ISA205))) {
        gen_inval_exception(ctx, POWERPC_EXCP_INVAL_INVAL);
        return;
    }
    sh = (8 * w) + 7 - bf;
    t0 = tcg_constant_i64(((uint64_t)FPIMM(ctx->opcode)) << (4 * sh));
    t1 = tcg_constant_i32(1 << sh);
    gen_fpscr_written();
    gen_helper_store_fpscr(tcg_env, t0, t1);
    if (unlikely(Rc(ctx->opcode) != 0)) {
        tcg_gen_trunc_tl_i32(cpu_crf[1], cpu_fpscr);
        tcg_gen_shri_i32(cpu_crf[1], cpu_crf[1], FPSCR_OX);
    }
    /* We can raise a deferred exception */
    gen_helper_fpscr_check_status(tcg_env);
}

/*
 * Celeritas: the single <-> double conversions of lfs/stfs (helper_todouble,
 * helper_tosingle) in generated code; only denormals (and, for stores,
 * doubles below the single normal range) call the helper.
 * CELERITAS_FPCONV=0 calls the helpers always; =check runs both and aborts
 * on a difference (helper_fpconv_check).
 */
static int fpconv_mode(void)
{
    static int mode = -1;

    if (mode < 0) {
        const char *e = getenv("CELERITAS_FPCONV");
        mode = e && *e == '0' ? 0 : e && !strcmp(e, "check") ? 2 : 1;
    }
    return mode;
}

/* CELERITAS_FPCONV_SHORT=0: lfs uses the long bit formula for every value */
static int fpconv_short(void)
{
    static int mode = -1;

    if (mode < 0) {
        const char *e = getenv("CELERITAS_FPCONV_SHORT");
        mode = !(e && *e == '0');
    }
    return mode;
}

static void gen_todouble(TCGv_i64 dest, TCGv_i32 arg)
{
    TCGLabel *slow = gen_new_label(), *done = gen_new_label();
    TCGv_i32 t = tcg_temp_new_i32();
    TCGv_i64 x = tcg_temp_new_i64(), y = tcg_temp_new_i64();

    /* denormal (0 < |arg| < 2^-126): the helper */
    tcg_gen_andi_i32(t, arg, 0x7fffffff);
    tcg_gen_subi_i32(t, t, 1);
    tcg_gen_brcondi_i32(TCG_COND_LTU, t, 0x007fffff, slow);

    /*
     * sign and exponent msb to bits 63:62, exponent rest and fraction to
     * 58:29; bits 61:59 are 111 for exponents 1..127 and 255 (Inf/NaN),
     * 000 for 128..254 and zero
     */
    tcg_gen_extu_i32_i64(x, arg);
    tcg_gen_andi_i64(y, x, 0xc0000000u);
    tcg_gen_shli_i64(y, y, 32);
    tcg_gen_andi_i64(dest, x, 0x3fffffffu);
    tcg_gen_shli_i64(dest, dest, 29);
    tcg_gen_or_i64(dest, dest, y);
    tcg_gen_extract_i32(t, arg, 23, 8);
    tcg_gen_subi_i32(t, t, 1);
    tcg_gen_setcondi_i32(TCG_COND_GEU, t, t, 127); /* 0 or 128..255 */
    tcg_gen_xori_i32(t, t, 1);                     /* 1..127 */
    {
        TCGv_i32 inf = tcg_temp_new_i32();
        tcg_gen_andi_i32(inf, arg, 0x7f800000);
        tcg_gen_setcondi_i32(TCG_COND_EQ, inf, inf, 0x7f800000);
        tcg_gen_or_i32(t, t, inf);
    }
    tcg_gen_extu_i32_i64(y, t);
    tcg_gen_muli_i64(y, y, 0x3800000000000000ull);
    tcg_gen_or_i64(dest, dest, y);
    tcg_gen_br(done);

    gen_set_label(slow);
    gen_helper_todouble(dest, arg);
    gen_set_label(done);
}

static void gen_tosingle(TCGv_i32 dest, TCGv_i64 arg)
{
    TCGLabel *slow = gen_new_label(), *done = gen_new_label();
    TCGv_i64 t = tcg_temp_new_i64();
    TCGv_i32 u = tcg_temp_new_i32();

    /* 0 < |arg| < 2^-126 (exponent <= 896): denormal or zero result */
    tcg_gen_andi_i64(t, arg, INT64_MAX);
    tcg_gen_subi_i64(t, t, 1);
    tcg_gen_brcondi_i64(TCG_COND_LTU, t, (897ull << 52) - 1, slow);

    /* bits 63:62 to 31:30, bits 58:29 to 29:0 (also right for zero) */
    tcg_gen_extract_i64(t, arg, 29, 30);
    tcg_gen_extrl_i64_i32(dest, t);
    tcg_gen_extrh_i64_i32(u, arg);
    tcg_gen_andi_i32(u, u, 0xc0000000u);
    tcg_gen_or_i32(dest, dest, u);
    tcg_gen_br(done);

    gen_set_label(slow);
    gen_helper_tosingle(dest, arg);
    gen_set_label(done);
}

/*
 * lfs: a normal single (exponent 1..254) becomes a double by moving the
 * exponent and fraction up 29 bits and adding the bias difference
 * (1023 - 127) << 52; sign extension puts the sign at bit 63 and the three
 * bits below it, which the and clears (the sum cannot carry into the sign:
 * 254 + 896 < 2048). Zero, Inf and NaN take gen_todouble's bit formula,
 * denormals its helper call, out of the normal path. With rt >= 0 each path
 * writes FPR rt itself, so no value lives across the join; with rt < 0 the
 * result is in dest.
 */
static void gen_todouble_short(TCGv_i64 dest, TCGv_i32 x, int rt)
{
    TCGLabel *other = gen_new_label(), *done = gen_new_label();
    TCGv_i32 t = tcg_temp_new_i32();

    tcg_gen_andi_i32(t, x, 0x7f800000);
    tcg_gen_subi_i32(t, t, 0x00800000);
    tcg_gen_brcondi_i32(TCG_COND_GEU, t, 0x7f000000, other);
    tcg_gen_ext_i32_i64(dest, x);
    tcg_gen_shli_i64(dest, dest, 29);
    tcg_gen_andi_i64(dest, dest, 0x8fffffffffffffffull);
    tcg_gen_addi_i64(dest, dest, 0x3800000000000000ull);
    if (rt >= 0) {
        set_fpr(rt, dest);
    }
    tcg_gen_br(done);
    gen_set_label(other);
    gen_todouble(dest, x);
    if (rt >= 0) {
        set_fpr(rt, dest);
    }
    gen_set_label(done);
}

/*
 * CELERITAS_FPLS2 (default on): lfs and stfs without values live across a
 * label, so TCG keeps them in registers (liveness reduces such temps to
 * the extended basic block) instead of syncing them to stack slots.
 */
static int fpls2(void)
{
    static int mode = -1;

    if (mode < 0) {
        const char *e = getenv("CELERITAS_FPLS2");
        mode = !(e && *e == '0');
    }
    return mode;
}

/*
 * lfs: the normal formula of gen_todouble_short goes to FPR rt before the
 * class test. Other values (zero, Inf, NaN, denormal) rebuild the loaded
 * word from that FPR, which is exact: the and cleared only copies of the
 * sign, and the bias sum cannot carry into bit 63, so
 * x = (d - bias) >> 29 for bits 30:0 and bit 63 of d for the sign. Guest
 * memory is read once. ra >= 0: the update of lfsu/lfsux, done after
 * the load, which is the only access that can fault.
 */
static void gen_lfs_fast(DisasContext *ctx, int rt, int ra, TCGv addr)
{
    TCGLabel *done = gen_new_label();
    TCGv_i32 x = tcg_temp_new_i32(), t = tcg_temp_new_i32();
    TCGv_i64 d = tcg_temp_new_i64(), y = tcg_temp_new_i64();

    tcg_gen_qemu_ld_i32(x, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
    if (ra >= 0) {
        tcg_gen_mov_tl(cpu_gpr[ra], addr);
    }
    tcg_gen_ext_i32_i64(d, x);
    tcg_gen_shli_i64(d, d, 29);
    tcg_gen_andi_i64(d, d, 0x8fffffffffffffffull);
    tcg_gen_addi_i64(d, d, 0x3800000000000000ull);
    set_fpr(rt, d);
    tcg_gen_andi_i32(t, x, 0x7f800000);
    tcg_gen_subi_i32(t, t, 0x00800000);
    if (ctx->hf_ool) {
        TCGLabel *other = gen_new_label();

        tcg_gen_brcondi_i32(TCG_COND_GEU, t, 0x7f000000, other);
        hf_ool_add(other, HF_OOL_LFS, 0, rt, 0, 0, 0, NULL,
                   ctx->base.pc_next);
        return;
    }
    tcg_gen_brcondi_i32(TCG_COND_LTU, t, 0x7f000000, done);

    /* fresh temps: these live across gen_todouble's labels */
    d = tcg_temp_new_i64();
    x = tcg_temp_new_i32();
    get_fpr(d, rt);
    tcg_gen_subi_i64(d, d, 0x3800000000000000ull);
    tcg_gen_shri_i64(y, d, 32);
    tcg_gen_andi_i64(y, y, 0x80000000u);
    tcg_gen_shri_i64(d, d, 29);
    tcg_gen_andi_i64(d, d, 0x7fffffffu);
    tcg_gen_or_i64(d, d, y);
    tcg_gen_extrl_i64_i32(x, d);
    d = tcg_temp_new_i64();
    gen_todouble(d, x);
    set_fpr(rt, d);
    gen_set_label(done);
}

/*
 * stfs: each path stores itself and the rare one re-reads FPR rt and
 * recomputes the address (from globals and constants only), so nothing
 * lives across its label. ra >= 0: the update of stfsu/stfsux.
 */
static void gen_stfs_fast(DisasContext *ctx, int rt, int ra, TCGv displ,
                          bool update)
{
    TCGLabel *slow = gen_new_label(), *done = gen_new_label();
    TCGv ea = do_ea_calc(ctx, ra, displ);
    TCGv_i64 a = tcg_temp_new_i64(), t = tcg_temp_new_i64();
    TCGv_i32 v = tcg_temp_new_i32(), u = tcg_temp_new_i32();

    get_fpr(a, rt);
    /* 0 < |a| < 2^-126 (exponent <= 896): denormal or zero result */
    tcg_gen_andi_i64(t, a, INT64_MAX);
    tcg_gen_subi_i64(t, t, 1);
    tcg_gen_brcondi_i64(TCG_COND_LTU, t, (897ull << 52) - 1, slow);
    tcg_gen_extract_i64(t, a, 29, 30);
    tcg_gen_extrl_i64_i32(v, t);
    tcg_gen_extrh_i64_i32(u, a);
    tcg_gen_andi_i32(u, u, 0xc0000000u);
    tcg_gen_or_i32(v, v, u);
    tcg_gen_qemu_st_i32(v, ea, ctx->mem_idx, DEF_MEMOP(MO_UL));
    if (update) {
        tcg_gen_mov_tl(cpu_gpr[ra], ea);
    }
    if (ctx->hf_ool) {
        /* the store may fault: the slow path steps the instruction again */
        hf_ool_add(slow, HF_OOL_STEP, 0, 0, 0, 0, 0, NULL, ctx->cia);
        return;
    }
    tcg_gen_br(done);

    gen_set_label(slow);
    ea = do_ea_calc(ctx, ra, displ);
    a = tcg_temp_new_i64();
    v = tcg_temp_new_i32();
    get_fpr(a, rt);
    gen_helper_tosingle(v, a);
    tcg_gen_qemu_st_i32(v, ea, ctx->mem_idx, DEF_MEMOP(MO_UL));
    if (update) {
        tcg_gen_mov_tl(cpu_gpr[ra], ea);
    }
    gen_set_label(done);
}

/* lfs/lfsx/lfsu/lfsux into FPR rt; false: the caller loads and converts */
static bool gen_lfs_fpr(DisasContext *ctx, int rt, TCGv addr)
{
    TCGv_i32 x;
    TCGv_i64 d;

    if (fpconv_mode() == 0 || fpconv_short() == 0) {
        return false;
    }
    x = tcg_temp_new_i32();
    d = tcg_temp_new_i64();
    tcg_gen_qemu_ld_i32(x, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
    if (fpconv_mode() == 2) {
        TCGv_i64 ref = tcg_temp_new_i64();
        gen_todouble_short(d, x, -1);
        gen_helper_todouble(ref, x);
        gen_helper_fpconv_check(d, ref, tcg_constant_i32(0),
                                tcg_constant_i32(0));
        set_fpr(rt, d);
    } else {
        gen_todouble_short(d, x, rt);
    }
    return true;
}

static void gen_qemu_ld32fs(DisasContext *ctx, TCGv_i64 dest, TCGv addr)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    tcg_gen_qemu_ld_i32(tmp, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
    switch (fpconv_mode()) {
    case 0:
        gen_helper_todouble(dest, tmp);
        break;
    case 2: {
        TCGv_i64 ref = tcg_temp_new_i64();
        gen_todouble(dest, tmp);
        gen_helper_todouble(ref, tmp);
        gen_helper_fpconv_check(dest, ref, tcg_constant_i32(0),
                                tcg_constant_i32(0));
        break;
    }
    default:
        gen_todouble(dest, tmp);
    }
}

/* lfdepx (external PID lfdx) */
static void gen_lfdepx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    CHK_SV(ctx);
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    tcg_gen_qemu_ld_i64(t0, EA, PPC_TLB_EPID_LOAD, DEF_MEMOP(MO_UQ));
    set_fpr(rD(ctx->opcode), t0);
}

/* lfdp */
static void gen_lfdp(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    gen_addr_imm_index(ctx, EA, 0);
    t0 = tcg_temp_new_i64();
    /*
     * We only need to swap high and low halves. gen_qemu_ld64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
    } else {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
    }
}

/* lfdpx */
static void gen_lfdpx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    gen_addr_reg_index(ctx, EA);
    t0 = tcg_temp_new_i64();
    /*
     * We only need to swap high and low halves. gen_qemu_ld64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
    } else {
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode), t0);
        tcg_gen_addi_tl(EA, EA, 8);
        gen_qemu_ld64_i64(ctx, t0, EA);
        set_fpr(rD(ctx->opcode) + 1, t0);
    }
}

/* lfiwax */
static void gen_lfiwax(DisasContext *ctx)
{
    TCGv EA;
    TCGv t0;
    TCGv_i64 t1;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new();
    t1 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    gen_qemu_ld32s(ctx, t0, EA);
    tcg_gen_ext_tl_i64(t1, t0);
    set_fpr(rD(ctx->opcode), t1);
}

/* lfiwzx */
static void gen_lfiwzx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    gen_qemu_ld32u_i64(ctx, t0, EA);
    set_fpr(rD(ctx->opcode), t0);
}

#define GEN_STXF(name, stop, opc2, opc3, type)                                \
static void glue(gen_, name##x)(DisasContext *ctx)                            \
{                                                                             \
    TCGv EA;                                                                  \
    TCGv_i64 t0;                                                              \
    if (unlikely(!ctx->fpu_enabled)) {                                        \
        gen_exception(ctx, POWERPC_EXCP_FPU);                                 \
        return;                                                               \
    }                                                                         \
    gen_set_access_type(ctx, ACCESS_FLOAT);                                   \
    EA = tcg_temp_new();                                                      \
    t0 = tcg_temp_new_i64();                                                  \
    gen_addr_reg_index(ctx, EA);                                              \
    get_fpr(t0, rS(ctx->opcode));                                             \
    gen_qemu_##stop(ctx, t0, EA);                                             \
}

static void gen_qemu_st32fs(DisasContext *ctx, TCGv_i64 src, TCGv addr)
{
    TCGv_i32 tmp = tcg_temp_new_i32();
    switch (fpconv_mode()) {
    case 0:
        gen_helper_tosingle(tmp, src);
        break;
    case 2: {
        TCGv_i32 ref = tcg_temp_new_i32();
        TCGv_i64 a = tcg_temp_new_i64(), b = tcg_temp_new_i64();
        gen_tosingle(tmp, src);
        gen_helper_tosingle(ref, src);
        tcg_gen_extu_i32_i64(a, tmp);
        tcg_gen_extu_i32_i64(b, ref);
        gen_helper_fpconv_check(a, b, tcg_constant_i32(1),
                                tcg_constant_i32(0));
        break;
    }
    default:
        gen_tosingle(tmp, src);
    }
    tcg_gen_qemu_st_i32(tmp, addr, ctx->mem_idx, DEF_MEMOP(MO_UL));
}

/* stfdepx (external PID lfdx) */
static void gen_stfdepx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    CHK_SV(ctx);
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    get_fpr(t0, rD(ctx->opcode));
    tcg_gen_qemu_st_i64(t0, EA, PPC_TLB_EPID_STORE, DEF_MEMOP(MO_UQ));
}

/* stfdp */
static void gen_stfdp(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_imm_index(ctx, EA, 0);
    /*
     * We only need to swap high and low halves. gen_qemu_st64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
    } else {
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
    }
}

/* stfdpx */
static void gen_stfdpx(DisasContext *ctx)
{
    TCGv EA;
    TCGv_i64 t0;
    if (unlikely(!ctx->fpu_enabled)) {
        gen_exception(ctx, POWERPC_EXCP_FPU);
        return;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    EA = tcg_temp_new();
    t0 = tcg_temp_new_i64();
    gen_addr_reg_index(ctx, EA);
    /*
     * We only need to swap high and low halves. gen_qemu_st64_i64
     * does necessary 64-bit byteswap already.
     */
    if (unlikely(ctx->le_mode)) {
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
    } else {
        get_fpr(t0, rD(ctx->opcode));
        gen_qemu_st64_i64(ctx, t0, EA);
        tcg_gen_addi_tl(EA, EA, 8);
        get_fpr(t0, rD(ctx->opcode) + 1);
        gen_qemu_st64_i64(ctx, t0, EA);
    }
}

/* Optional: */
static inline void gen_qemu_st32fiw(DisasContext *ctx, TCGv_i64 arg1, TCGv arg2)
{
    TCGv t0 = tcg_temp_new();
    tcg_gen_trunc_i64_tl(t0, arg1),
    gen_qemu_st32(ctx, t0, arg2);
}
/* stfiwx */
GEN_STXF(stfiw, st32fiw, 0x17, 0x1E, PPC_FLOAT_STFIWX);

/*            Floating-point Load/Store Instructions                         */
static bool do_lsfpsd(DisasContext *ctx, int rt, int ra, TCGv displ,
                      bool update, bool store, bool single)
{
    TCGv ea;
    TCGv_i64 t0;
    REQUIRE_INSNS_FLAGS(ctx, FLOAT);
    REQUIRE_FPU(ctx);
    if (update && ra == 0) {
        gen_invalid(ctx);
        return true;
    }
    gen_set_access_type(ctx, ACCESS_FLOAT);
    if (single && fpconv_mode() == 1 && fpls2()) {
        if (store) {
            gen_stfs_fast(ctx, rt, ra, displ, update);
        } else if (fpconv_short()) {
            gen_lfs_fast(ctx, rt, update ? ra : -1, do_ea_calc(ctx, ra, displ));
        } else {
            goto general;
        }
        return true;
    }
general:
    t0 = tcg_temp_new_i64();
    ea = do_ea_calc(ctx, ra, displ);
    if (store) {
        get_fpr(t0, rt);
        if (single) {
            gen_qemu_st32fs(ctx, t0, ea);
        } else {
            gen_qemu_st64_i64(ctx, t0, ea);
        }
    } else if (!(single && gen_lfs_fpr(ctx, rt, ea))) {
        if (single) {
            gen_qemu_ld32fs(ctx, t0, ea);
        } else {
            gen_qemu_ld64_i64(ctx, t0, ea);
        }
        set_fpr(rt, t0);
    }
    if (update) {
        tcg_gen_mov_tl(cpu_gpr[ra], ea);
    }
    return true;
}

static bool do_lsfp_D(DisasContext *ctx, arg_D *a, bool update, bool store,
                      bool single)
{
    return do_lsfpsd(ctx, a->rt, a->ra, tcg_constant_tl(a->si), update, store,
                     single);
}

static bool do_lsfp_PLS_D(DisasContext *ctx, arg_PLS_D *a, bool update,
                          bool store, bool single)
{
    arg_D d;
    if (!resolve_PLS_D(ctx, &d, a)) {
        return true;
    }
    return do_lsfp_D(ctx, &d, update, store, single);
}

static bool do_lsfp_X(DisasContext *ctx, arg_X *a, bool update,
                      bool store, bool single)
{
    return do_lsfpsd(ctx, a->rt, a->ra, cpu_gpr[a->rb], update, store, single);
}

TRANS(LFS, do_lsfp_D, false, false, true)
TRANS(LFSU, do_lsfp_D, true, false, true)
TRANS(LFSX, do_lsfp_X, false, false, true)
TRANS(LFSUX, do_lsfp_X, true, false, true)
TRANS(PLFS, do_lsfp_PLS_D, false, false, true)

TRANS(LFD, do_lsfp_D, false, false, false)
TRANS(LFDU, do_lsfp_D, true, false, false)
TRANS(LFDX, do_lsfp_X, false, false, false)
TRANS(LFDUX, do_lsfp_X, true, false, false)
TRANS(PLFD, do_lsfp_PLS_D, false, false, false)

TRANS(STFS, do_lsfp_D, false, true, true)
TRANS(STFSU, do_lsfp_D, true, true, true)
TRANS(STFSX, do_lsfp_X, false, true, true)
TRANS(STFSUX, do_lsfp_X, true, true, true)
TRANS(PSTFS, do_lsfp_PLS_D, false, true, true)

TRANS(STFD, do_lsfp_D, false, true, false)
TRANS(STFDU, do_lsfp_D, true, true, false)
TRANS(STFDX, do_lsfp_X, false, true, false)
TRANS(STFDUX, do_lsfp_X, true, true, false)
TRANS(PSTFD, do_lsfp_PLS_D, false, true, false)

#undef GEN_LDF
#undef GEN_LDUF
#undef GEN_LDUXF
#undef GEN_LDXF
#undef GEN_LDFS

#undef GEN_STF
#undef GEN_STUF
#undef GEN_STUXF
#undef GEN_STXF
#undef GEN_STFS

/*
 * Celeritas: on to the next instruction from an out-of-line slow path,
 * through a site cache (gen_lookup_site_and_goto_ptr): the target never
 * changes, and neither does the block's FPU state.
 */
static void gen_hf_ool_exit(DisasContext *ctx, target_ulong pc)
{
    TBSite *site = NULL;

    gen_update_nip(ctx, pc);
    if (direct_sites_ok() &&
        !(tb_cflags(ctx->base.tb) & (CF_NO_GOTO_PTR | CF_USE_ICOUNT | CF_PCREL))) {
        site = tb_site_new();
    }
    if (!site) {
        tcg_gen_lookup_and_goto_ptr();
        return;
    }
    site->from = pc - 4;
    tcg_gen_lookup_site_and_goto_ptr(site, tcg_constant_i64(pc));
}

/* Celeritas: the out-of-line slow paths of a block (see HfOolPath) */
static void gen_hf_ool_paths(DisasContext *ctx)
{
    guint i;

    for (i = 0; hf_ool_list && i < hf_ool_list->len; i++) {
        HfOolPath *p = &g_array_index(hf_ool_list, HfOolPath, i);
        TCGv_i64 a = tcg_temp_new_i64(), b = tcg_temp_new_i64();
        TCGv_i64 c = tcg_temp_new_i64();

        gen_set_label(p->label);
        switch (p->kind) {
        case HF_OOL_ARITH:
            tcg_gen_ld_i64(a, tcg_env, fpr_offset(p->fa));
            tcg_gen_ld_i64(b, tcg_env, fpr_offset(p->fb));
            if (p->fc >= 0) {
                tcg_gen_ld_i64(c, tcg_env, fpr_offset(p->fc));
            } else {
                tcg_gen_movi_i64(c, 0);
            }
            if (celeritas_hf_inline == 2) {
                gen_helper_HF_ICHK(tcg_env, tcg_constant_i32(p->opn), a, b, c,
                                   tcg_constant_i64(0));
            }
            if (p->fc >= 0) {
                ((hf_helper3 *)p->hf)(tcg_env, a, b, c,
                                      tcg_constant_i32(p->frt));
            } else {
                ((hf_helper2 *)p->hf)(tcg_env, a, b,
                                      tcg_constant_i32(p->frt));
            }
            gen_hf_ool_exit(ctx, p->pc);
            break;
        case HF_OOL_LFS: {
            /* the loaded word from the normal formula's double (lfs) */
            TCGv_i32 x = tcg_temp_new_i32();

            tcg_gen_ld_i64(a, tcg_env, fpr_offset(p->frt));
            tcg_gen_subi_i64(a, a, 0x3800000000000000ull);
            tcg_gen_shri_i64(b, a, 32);
            tcg_gen_andi_i64(b, b, 0x80000000u);
            tcg_gen_shri_i64(a, a, 29);
            tcg_gen_andi_i64(a, a, 0x7fffffffu);
            tcg_gen_or_i64(a, a, b);
            tcg_gen_extrl_i64_i32(x, a);
            gen_todouble(c, x);
            tcg_gen_st_i64(c, tcg_env, fpr_offset(p->frt));
            gen_hf_ool_exit(ctx, p->pc);
            break;
        }
        case HF_OOL_STEP:
            gen_update_nip(ctx, p->pc);
            gen_helper_HF_STEP(tcg_env);
            break;
        }
    }
}
