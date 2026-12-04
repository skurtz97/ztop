/**
 * @file zsys.h
 * @brief Umbrella header for libzsys -- standalone z/OS system, storage,
 *        USS, JES2, and EMCS console collector library.
 *
 * Link against libzsys.a (`-lzsys`).  All control-block readers (CVT, ECVT,
 * SMCA, ASVT, ASMVT, CSD, PCCA, RCE, IPA, SSCT, LLT, SYMBT), VSMLIST, CSVAPF,
 * USS process/filesystem/user readers, and JES2 SSI 80/85 work in problem
 * state without APF authorization.  Only EMCS console operations (zmcs.h)
 * require APF (`extattr +a`) and READ on `MVS.MCSOPER.<consname>`.
 */
#ifndef ZSYS_UMBRELLA_H
#define ZSYS_UMBRELLA_H

#define ZSYS_VERSION_MAJOR 0
#define ZSYS_VERSION_MINOR 5
#define ZSYS_VERSION_PATCH 0
#define ZSYS_VERSION_STR "0.5.0"

#ifdef __cplusplus
extern "C" {
#endif

#include "jes.h"
#include "mdb.h"
#include "sys.h"
#include "uss.h"
#include "vsm.h"
#include "zmcs.h"
#include "zssi.h"

/** @brief Runtime capabilities reported by libzsys. */
typedef struct zsys_caps {
    const char *version; /**< ZSYS_VERSION_STR */
    bool is_zos;         /**< true when compiled and running on z/OS */
    bool has_cvt;        /**< true when CVT/ASVT control blocks are readable */
} zsys_caps;

/** @brief Query runtime platform and collector availability. */
void zsys_get_caps(zsys_caps *out);

#ifdef __cplusplus
}
#endif

#endif /* ZSYS_UMBRELLA_H */
