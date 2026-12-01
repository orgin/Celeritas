/* Celeritas: guest routines done by the host (celeritas_funcs.c) */
#ifndef PPC_CELERITAS_FUNCS_H
#define PPC_CELERITAS_FUNCS_H
enum { CEL_FN_AES_ENCRYPT, CEL_FN_GCM_GMULT, CEL_FN_GCM_GHASH, CEL_FN_GCM_ENC, CEL_FN_GCM_DEC, CEL_FN_COUNT };
/* the routine starting at pc (its first word already read), or -1 */
int celeritas_func_at(CPUState *cs, target_ulong pc, uint32_t first);
#endif
