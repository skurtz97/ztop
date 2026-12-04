/**
 * @file zssi.h
 * @brief Problem-state AMODE 31 trampoline for JES2 SSI (80/85) and SVC 99.
 *
 * IEFSSREQ (SSI 80 Extended Status, SSI 85 Job Modify) and DYNALLOC
 * (SVC 99 for SPOOL Data Set Browse) all run in problem state, key 8,
 * with no APF requirement, but require AMODE 31 and 31-bit control blocks
 * below 2 GB (SA23-1391, SA32-0985).  src/zssi.s switches from AMODE 64
 * to AMODE 31, issues the service, and switches back.
 */
#ifndef ZTOP_ZSSI_H
#define ZTOP_ZSSI_H

#include <stdint.h>

/** Operations for zssi_req.op. */
enum zssi_op {
    ZSSI_REQ = 0, /**< IEFSSREQ on 31-bit SSOB at ptr */
    ZSSI_MOD = 1, /**< SSI 85 IAZSSJM job modify (hold/release/cancel/purge) */
    ZSSI_DYN = 2, /**< DYNALLOC (SVC 99) on 31-bit S99RB at ptr */
    ZSSI_APF = 3, /**< CSVAPF REQUEST=LIST (ptr=ansarea, act=anslen, rbptr=pl) */
};

/** Actions for ZSSI_MOD (IAZSSJM SSJMTYPE, SYS1.MACLIB(IAZSSJM)). */
enum zssi_mod_act {
    ZSSI_HOLD = 4,    /**< SSJMHOLD */
    ZSSI_RELEASE = 8, /**< SSJMRLS */
    ZSSI_PURGE = 12,  /**< SSJMPRG */
    ZSSI_CANCEL = 16, /**< SSJMCANC */
};

/**
 * @brief Request block for src/zssi.s (must live below 2 GB).
 *
 * Offsets are asserted in src/jes.c under __MVS__ and must match src/zssi.s.
 */
typedef struct zssi_req {
    int op;                                /**< 0: enum zssi_op */
    unsigned ptr;                          /**< 4: 31-bit SSOB / S99RB / work */
    int act;                               /**< 8: enum zssi_mod_act */
    char jobid[8];                         /**< 12: 8-byte EBCDIC jobid */
    int rc;                                /**< 20: R15 from IEFSSREQ/SVC99 */
    int ssob_rc;                           /**< 24: SSOBRETN (ZSSI_MOD) */
    int rsn;                               /**< 28: SSJMRETN (ZSSI_MOD) */
    unsigned rbptr;                        /**< 32: scratch ptr word (bit0=1) */
    unsigned pad;                          /**< 36: align save[] to 8 */
    alignas(8) unsigned long long save[18];/**< 40: 31-bit save area */
    alignas(8) unsigned long long ret;     /**< 184: caller's 64-bit R14 */
    alignas(8) unsigned long long regs[12];/**< 192: caller's 64-bit R2..R13 */
} zssi_req;

static_assert(alignof(zssi_req) == 8, "zssi_req needs 8-byte alignment");

static inline unsigned zssi_addr(const void *p) {
    uintptr_t a = (uintptr_t)p;

    return a < 0x80000000u ? (unsigned)a : 0u;
}

#ifdef __MVS__
int zssi(zssi_req *req) __asm__("ZSSI");
#pragma linkage(zssi, OS)
#else
int zssi(zssi_req *req);
#endif

#endif /* ZTOP_ZSSI_H */
