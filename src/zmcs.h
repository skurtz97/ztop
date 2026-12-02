/**
 * @file zmcs.h
 * @brief Extended MCS console: the one service that needs supervisor
 *        state.
 *
 * MCSOPER and MCSOPMSG both require supervisor state (SA22-7614-..,
 * "MCSOPER - Environment": minimum authorization supervisor state and
 * any PSW key), and MCSOPMSG also wants access-register mode, so the
 * calls live in src/zmcs.s: it switches to
 * supervisor state, calls the macro, switches back, and hands the
 * caller a copy of the message data block (MDB, IEAVM105, 160 bytes
 * plus text).  Nothing else in ztop needs a privileged instruction.
 *
 * The alternative, an EMCS console opened through an authorized
 * caller, is what this is: the program must be marked APF
 * (`extattr +ap ./ztop`, Makefile target `auth`) and the user needs
 * READ on MVS.MCSOPER.consname.
 *
 * The stub builds the MCSOPER/MODESET control blocks in its own CSECT, so
 * it is a 31-bit module of its own: an assembler CSECT linked into an
 * XPLINK program object is read-only, and the macros store into those
 * blocks (measured on CBT, 2026-11-27).  See the header of src/zmcs.s.
 *
 * The offsets in zmcs_req are the stub's interface and are checked in
 * src/ztop.c.  Keep the two in step.
 */
#ifndef ZTOP_ZMCS_H
#define ZTOP_ZMCS_H

#include <stdint.h>

/** Operations for zmcs_req.op. */
enum zmcs_op {
    ZMCS_ACTIVATE = 0,   /**< open the console, fills consid */
    ZMCS_GETMSG = 1,     /**< one message into buf, length in len */
    ZMCS_DEACTIVATE = 2, /**< close the console */
    ZMCS_CMD = 3,        /**< issue MVS command via MGCRE (buf: 2B len + text) */
};

/**
 * @brief The request block the stub reads and writes.
 *
 * The stub is AMODE 31, so every address in here is a 31-bit address
 * held in a 4-byte field, and everything it points at -- plus this block
 * itself -- has to be below 2 GB.  In the 64-bit build that means
 * __malloc31; zmcs_addr() refuses an object above the bar instead of
 * letting it be truncated into a different address.
 */
typedef struct zmcs_req {
    int op;                      /**< 0: one of enum zmcs_op */
    unsigned name;               /**< 4: 31-bit: 8 byte console name */
    unsigned consid;             /**< 8: 31-bit: console id, out */
    unsigned buf;                /**< 12: 31-bit: MDB copy destination */
    unsigned len;                /**< 16: 31-bit: in capacity, out copied */
    int rc;                      /**< 20: service return code */
    int rsn;                     /**< 24: service reason code */
    unsigned char ecb[4];        /**< 28: MSGECB, posted on a message */
    unsigned alet;               /**< 32: MCSCSAA: ALET, from the service */
    alignas(8) unsigned long long save[18]; /**< 40: the stub's save area */
    alignas(8)
    unsigned long long ret;         /**< 184: the caller's R14, 64 bits */
    alignas(8)
    unsigned long long regs[12];    /**< 192: the caller's R2..R13, 64 bits */
    unsigned csa;                /**< 288: 31-bit: MCSCSA, from it */
    alignas(8) unsigned char plist[256]; /**< 296: MF=(E) macro parm list */
} zmcs_req;

/** @brief The 31-bit address of an object, or 0 if it is above 2 GB.
 *
 * 0 is never a valid address here, so the service refuses the call
 * rather than writing through the low half of a 64-bit address. */
static inline unsigned zmcs_addr(const void *p) {
    uintptr_t a = (uintptr_t)p;

    return a < 0x80000000u ? (unsigned)a : 0u;
}

/* The stub stores into ret and regs with STMG and MCSCSA is a doubleword
 * data area, so the block has to be doubleword aligned on the C side
 * too: the alignment is part of the interface the assembler offsets
 * assume, not a side effect of save[] being 64 bits wide. */
static_assert(alignof(zmcs_req) == 8,
              "zmcs_req: save[] and MCSCSA need a doubleword");

/** Largest MDB we copy out of the console's data space. */
enum { ZMCS_MDB_MAX = 4096 };

#ifdef __MVS__
/* HLASM upcases the ESD name of the CSECT, so the assembler side is
 * exported as ZMCS whatever case the source is written in, and the C
 * side has to ask for that name.  The stub is not XPLINK, so the call
 * uses the OS linkage convention, exactly like src/zvslist.S. */
int zmcs(zmcs_req *req) __asm__("ZMCS");
#pragma linkage(zmcs, OS)
#else
int zmcs(zmcs_req *req);
#endif

#endif /* ZTOP_ZMCS_H */
