/**
 * @file sys.h
 * @brief The system's identity, its IPL, its storage and its address spaces.
 *
 * Everything here is a documented programming interface reached from the
 * CVT at PSA+0x10: CVTSNAME, CVTSMCA, CVTRLSTG, CVTASMVT and CVTASVT, the
 * ASVT/ASCB chain, and the SMCA and ASMVT control blocks behind them.
 * Reading them needs only problem state, so none of this needs an
 * authorized service.
 */
#ifndef ZTOP_SYS_H
#define ZTOP_SYS_H

#include <stddef.h>
#include <stdint.h>

enum {
    ZJOB_MAX = 512,
    ZSUBSYS_MAX = 128,
    ZLNKLST_MAX = 256,
    ZSYM_MAX = 256,
    ZAPF_MAX = 512,
};

/** @brief One address space. */
typedef struct zjob {
    unsigned int asid;
    uint32_t ascb;
    uint32_t tsb; /**< ASCBTSB (+0x3C): non-zero for TSO/E users */
    char name[9];
} zjob;

/** @brief The IPL date and time, decoded from the SMCA. */
typedef struct zipl {
    unsigned int year;
    unsigned int month;
    unsigned int day; /**< day of month */
    unsigned int hour;
    unsigned int minute;
    unsigned int second;
} zipl;

/** @brief What the system view shows. */
typedef struct zsys {
    char sysname[9];
    char host[65];
    char os[64];
    char machine[32];
    unsigned int slots; /**< ASVT entries, used or free */
    int njobs;
    zjob job[ZJOB_MAX];
    bool ipl_ok;
    zipl ipl;
    uint64_t real_k; /**< real storage online at IPL, in K */
    uint32_t cvt;
    uint32_t smca;
} zsys;

/**
 * @brief Decode SMCAIDTE (0CYYDDDF, packed) and SMCAITME (hundredths).
 * @param date SMCAIDTE as read.
 * @param hundredths SMCAITME as read.
 * @param out Where to write.
 * @return false when the fields do not describe a real date and time.
 */
bool zipl_decode(uint32_t date, uint32_t hundredths, zipl *out);

/**
 * @brief Fill @p z from the CVT, the SMCA and the ASVT.
 * @param z Where to write.
 * @return false when this is not z/OS, with @c z untouched.
 */
bool zsys_read(zsys *z);

/** @brief Auxiliary storage state, from the ASMVT. */
typedef struct zpage {
    bool common_pds; /**< a common page data set exists */
    bool common_full;
    bool plpa_pds;
    bool plpa_full;
    bool local_paging; /**< local page data sets are in use */
    bool vio_journaling;
    bool quick_start;
    bool warm_start;
    unsigned int vio_ci; /**< control intervals in the VIO journal */
    uint32_t asmvt;
} zpage;

/**
 * @brief Fill @p p from the ASMVT.
 * @param p Where to write.
 * @return false when this is not z/OS or there is no ASMVT.
 */
bool zpage_read(zpage *p);

/** @brief One MVS subsystem from the SSCVT (SSCT) chain (iead400 Table 348). */
typedef struct zsubsys {
    char name[5];      /**< SSCTSNAM, 4-char subsystem name */
    uint32_t ssct;     /**< 31-bit address of this SSCT */
    uint32_t ssvt;     /**< SSCTSSVT: non-zero when active */
    uint32_t sscx;     /**< SSCTSCTX: non-zero when dynamic */
    unsigned char ssid;/**< SSCTSSID: 2=JES2, 3=JES3, 0=other */
    unsigned char flg1;/**< SSCTFLG1: 0x40=UPSS, 0x20=ARDR, 0x10=LDEL */
    bool primary;      /**< matches JESCT JESPJESN */
} zsubsys;

typedef struct zsubsys_list {
    zsubsys sub[ZSUBSYS_MAX];
    int nsub;
    char primary[5];
    bool truncated;
} zsubsys_list;

/** @brief Parse one 36-byte SSCT block (unit-tested on Linux). */
bool zsubsys_parse(const unsigned char *ssct_bytes, size_t len, uint32_t addr,
                   const char *primary, zsubsys *out);

/** @brief Walk CVT -> JESCT -> SSCT chain in problem state (z/OS only). */
bool zsubsys_read(zsubsys_list *out);

/** @brief Active LNKLST datasets from CVT+0x4DC (CVTLLTA -> LLT). */
typedef struct zlnklst {
    char dsn[ZLNKLST_MAX][45];
    int ndsn;
    bool truncated;
} zlnklst;

bool zlnklst_parse(const unsigned char *llt, size_t len, zlnklst *out);
bool zlnklst_read(zlnklst *out);

/** @brief Static system symbols from CVT+0x8C (ECVT) -> ECVT+0x128 (SYMBT). */
typedef struct zsym {
    char name[20];
    char value[48];
} zsym;

typedef struct zsym_list {
    zsym sym[ZSYM_MAX];
    int nsym;
    bool truncated;
} zsym_list;

bool zsym_parse(const unsigned char *tbl, size_t len, zsym_list *out);
bool zsym_read(zsym_list *out);

/** @brief APF-authorized datasets from CSVAPF REQUEST=LIST (APFHDR/APFE). */
typedef struct zapf_entry {
    char dsn[45];
    char vol[7];
    bool sms;
} zapf_entry;

typedef struct zapf_list {
    zapf_entry entry[ZAPF_MAX];
    int nentry;
    bool truncated;
} zapf_list;

bool zapf_parse(const unsigned char *ans, size_t len, zapf_list *out);

#endif
