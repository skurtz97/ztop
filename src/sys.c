/**
 * @file sys.c
 * @brief System identity and address spaces.
 *
 * The only z/OS-specific reads are four documented control blocks: the
 * CVT at PSA+0x10, CVTSNAME at CVT+0x154, CVTASVT at CVT+0x22C, and the
 * ASVT/ASCB chain below it.  Everything else (host name, release) comes
 * from the C library, so the structure is the same on any host.
 */
#include "zsys.h"

#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

#ifdef __MVS__
#include <stdint.h>

/** @brief Read a big-endian halfword from an absolute address. */
static uint32_t rd32(uintptr_t a) {
    uint32_t v;

    memcpy(&v, (const void *)a, sizeof v);
    return v;
}

/** @brief Read a big-endian halfword from an absolute address. */
static uint16_t rd16(uintptr_t a) {
    uint16_t v;

    memcpy(&v, (const void *)a, sizeof v);
    return v;
}

/** @brief A 31-bit pointer, as the control blocks store it.
 *
 * A 31-bit-address pointer read as a word can have bit 0 set (the CVT is
 * at 0x00FCxxxx and often shows as 0x80FCxxxx).  In a 31-bit program the
 * hardware ignores that bit; a 64-bit pointer with it set does not exist,
 * so every address taken from a data area goes through here. */
static uintptr_t ptr31(uint32_t v) {
    return (uintptr_t)(v & 0x7FFFFFFFu);
}

/** @brief Read one byte from an absolute address. */
static unsigned char rd8(uintptr_t a) {
    return *(const unsigned char *)a;
}

/** @brief Copy an EBCDIC field and trim its blanks.
 *
 * The program runs in EBCDIC mode, and the terminal converts on output,
 * so the bytes are kept as read; only the trailing blanks (X'40') go. */
static void ebcdic(char *dst, size_t dstlen, const void *src, size_t srclen) {
    size_t n;

    if (dstlen == 0)
        return;
    n = srclen < dstlen - 1 ? srclen : dstlen - 1;
    if (n > 0)
        memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && (unsigned char)dst[n - 1] == 0x40)
        dst[--n] = '\0';
}
#endif

/** @brief One nibble of a packed-decimal field. */
static unsigned int nib(uint32_t v, unsigned int shift) {
    return (v >> shift) & 0xFu;
}

bool zipl_decode(uint32_t date, uint32_t hundredths, zipl *out) {
    static const unsigned int mdays[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31,
    };
    unsigned int century = nib(date, 24);
    unsigned int yy = nib(date, 20) * 10 + nib(date, 16);
    unsigned int ddd = nib(date, 12) * 100 + nib(date, 8) * 10 + nib(date, 4);
    unsigned int year, leap, secs, month = 0, day;

    if (century > 1 || ddd == 0 || ddd > 366)
        return false;
    year = (century == 1 ? 2000u : 1900u) + yy;
    leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 1u : 0u;
    if (ddd > 365 + leap)
        return false;
    secs = hundredths / 100;
    if (hundredths % 100 > 99 || secs >= 24 * 3600)
        return false;

    day = ddd;
    for (month = 0; month < 12; month++) {
        unsigned int len = mdays[month] + (month == 1 ? leap : 0);

        if (day <= len)
            break;
        day -= len;
    }
    out->year = year;
    out->month = month + 1;
    out->day = day;
    out->hour = secs / 3600;
    out->minute = (secs / 60) % 60;
    out->second = secs % 60;
    return true;
}

bool zsys_parse_cpuid(const char *cpuid, char *serial, size_t serial_len,
                      char *type, size_t type_len) {
    if (serial_len > 0)
        serial[0] = '\0';
    if (type_len > 0)
        type[0] = '\0';
    if (cpuid == nullptr || strlen(cpuid) < 12)
        return false;
    if (serial_len >= 7) {
        (void)memcpy(serial, cpuid + 2, 6);
        serial[6] = '\0';
    }
    if (type_len >= 5) {
        (void)memcpy(type, cpuid + 8, 4);
        type[4] = '\0';
    }
    return true;
}

const char *zsys_model_name(const char *type) {
    if (type == nullptr)
        return "";
    if (strcmp(type, "9175") == 0)
        return "IBM z17";
    if (strcmp(type, "3931") == 0 || strcmp(type, "3932") == 0)
        return "IBM z16";
    if (strcmp(type, "8561") == 0 || strcmp(type, "8562") == 0)
        return "IBM z15";
    if (strcmp(type, "3906") == 0 || strcmp(type, "3907") == 0)
        return "IBM z14";
    if (strcmp(type, "2964") == 0 || strcmp(type, "2965") == 0)
        return "IBM z13";
    if (strcmp(type, "2827") == 0 || strcmp(type, "2828") == 0)
        return "IBM zEC12/zBC12";
    if (strcmp(type, "1090") == 0 || strcmp(type, "1091") == 0)
        return "IBM zPDT";
    return "";
}

void zsys_get_caps(zsys_caps *out) {
    if (out == nullptr)
        return;
    out->version = ZSYS_VERSION_STR;
#ifdef __MVS__
    out->is_zos = true;
    out->has_cvt = ptr31(rd32(0x10)) != 0;
#else
    out->is_zos = false;
    out->has_cvt = false;
#endif
}

bool zsys_read(zsys *z) {
#ifdef __MVS__
    uintptr_t cvt, asvt, ecvt, csd, rce, ipa, pccat, ucb;
    uint32_t maxu, entry;
    unsigned int i;

    memset(z, 0, sizeof *z);
    cvt = ptr31(rd32(0x10));
    asvt = ptr31(rd32(cvt + 0x22C));
    if (cvt == 0 || asvt == 0)
        return false;

    ebcdic(z->sysname, sizeof z->sysname, (const void *)(cvt + 0x154), 8);
    if (cvt >= 0x28) {
        uint16_t mdl;

        ebcdic(z->prodn, sizeof z->prodn, (const void *)(cvt - 0x28), 8);
        ebcdic(z->prodi, sizeof z->prodi, (const void *)(cvt - 0x20), 8);
        mdl = rd16(cvt - 6);
        if (mdl != 0)
            (void)snprintf(z->cpu_type, sizeof z->cpu_type, "%04X",
                           (unsigned)mdl);
    }
    maxu = rd32(asvt + 0x204);
    z->slots = maxu > 0x10000 ? 0x10000 : maxu;
    for (i = 0; i < z->slots && z->njobs < ZJOB_MAX; i++) {
        zjob *j = &z->job[z->njobs];
        uint32_t namep;

        entry = rd32(asvt + 0x210 + (uintptr_t)i * 4);
        if (entry & 0x80000000u)
            continue; /* ASID is free */
        j->ascb = (uint32_t)ptr31(entry);
        j->asid = rd16(ptr31(entry) + 0x24);
        j->tsb = rd32(ptr31(entry) + 0x3C); /* ASCBTSB: non-zero for TSO */
        /* ASCBJBNI (X'AC') is the job name of an initiated program, i.e. a
         * batch job; ASCBJBNS (X'B0') is the name a start, mount or logon
         * gave.  A batch job has only the former, so preferring BNS would
         * leave every batch address space nameless.  IEAD100, ASCB. */
        namep = rd32(ptr31(entry) + 0xAC);
        if (namep == 0)
            namep = rd32(ptr31(entry) + 0xB0);
        if (namep == 0)
            continue;
        ebcdic(j->name, sizeof j->name, (const void *)ptr31(namep), 8);
        if (j->name[0] != '\0')
            z->njobs++;
    }
    z->cvt = (uint32_t)cvt;
    z->smca = (uint32_t)ptr31(rd32(cvt + 0xC4));
    z->real_k = rd32(cvt + 0x358);
    if (z->smca != 0) {
        ebcdic(z->smfid, sizeof z->smfid,
               (const void *)((uintptr_t)z->smca + 0x10), 4);
        z->ipl_ok = zipl_decode(rd32((uintptr_t)z->smca + 340),
                                rd32((uintptr_t)z->smca + 336), &z->ipl);
    }
    ecvt = ptr31(rd32(cvt + 0x8C));
    z->ecvt = (uint32_t)ecvt;
    if (ecvt != 0) {
        char pver[3], prel[3], pmod[3];

        ebcdic(z->sysplex, sizeof z->sysplex, (const void *)(ecvt + 0x08), 8);
        ebcdic(z->loadparm, sizeof z->loadparm, (const void *)(ecvt + 0xA0), 8);
        ebcdic(z->clone, sizeof z->clone, (const void *)(ecvt + 0x108), 2);
        ebcdic(z->hw_name, sizeof z->hw_name, (const void *)(ecvt + 0x150), 8);
        ebcdic(z->lpar_name, sizeof z->lpar_name, (const void *)(ecvt + 0x158),
               8);
        ebcdic(z->vm_name, sizeof z->vm_name, (const void *)(ecvt + 0x160), 8);
        ebcdic(z->prod_name, sizeof z->prod_name, (const void *)(ecvt + 0x1F0),
               16);
        ebcdic(pver, sizeof pver, (const void *)(ecvt + 0x200), 2);
        ebcdic(prel, sizeof prel, (const void *)(ecvt + 0x202), 2);
        ebcdic(pmod, sizeof pmod, (const void *)(ecvt + 0x204), 2);
        if (pver[0] != '\0')
            (void)snprintf(z->prod_ver, sizeof z->prod_ver, "%s.%s.%s", pver,
                           prel[0] ? prel : "00", pmod[0] ? pmod : "00");
        ipa = ptr31(rd32(ecvt + 0x188));
        z->ipa = (uint32_t)ipa;
        if (ipa != 0) {
            char lp[9];

            ebcdic(lp, sizeof lp, (const void *)(ipa + 0x10), 8);
            if (lp[0] != '\0')
                (void)snprintf(z->loadparm, sizeof z->loadparm, "%s", lp);
            ebcdic(z->loadxx, sizeof z->loadxx, (const void *)(ipa + 0x14), 2);
            ebcdic(z->nucid, sizeof z->nucid, (const void *)(ipa + 0x17), 1);
            /* IPASCAT (+0xE0): SYSCAT card; master catalog DSN starts at +10 */
            ebcdic(z->syscat, sizeof z->syscat, (const void *)(ipa + 0xE0 + 10),
                   44);
        }
    }
    csd = ptr31(rd32(cvt + 0x294));
    z->csd = (uint32_t)csd;
    if (csd != 0) {
        uint16_t ol = rd16(csd + 0x0A);

        if ((ol & 0x8000u) == 0)
            z->cpus_online = ol;
        z->lpar_num = *(const unsigned char *)(csd + 0xFC);
    }
    pccat = ptr31(rd32(cvt + 0x2FC));
    z->pccat = (uint32_t)pccat;
    if (pccat != 0) {
        for (i = 0; i < 64; i++) {
            uintptr_t pcca = ptr31(rd32(pccat + (uintptr_t)i * 4));

            if (pcca != 0) {
                char ser[7], typ[5];

                ebcdic(z->cpu_id, sizeof z->cpu_id, (const void *)(pcca + 4),
                       12);
                if (zsys_parse_cpuid(z->cpu_id, ser, sizeof ser, typ,
                                     sizeof typ)) {
                    (void)snprintf(z->cpu_serial, sizeof z->cpu_serial, "%s",
                                   ser);
                    if (z->cpu_type[0] == '\0')
                        (void)snprintf(z->cpu_type, sizeof z->cpu_type, "%s",
                                       typ);
                }
                break;
            }
        }
    }
    rce = ptr31(rd32(cvt + 0x490));
    z->rce = (uint32_t)rce;
    if (rce != 0) {
        uint32_t pool = rd32(rce + 0x04);
        uint32_t afc = rd32(rce + 0x88);

        if ((pool & 0x80000000u) == 0)
            z->real_frames = pool;
        if ((afc & 0x80000000u) == 0)
            z->avail_frames = afc;
    }
    ucb = ptr31(rd32(cvt + 0x30));
    if (ucb != 0) {
        uint16_t chan = rd16(ucb + 0x04);

        (void)snprintf(z->ipl_dev, sizeof z->ipl_dev, "%04X", (unsigned)chan);
        ebcdic(z->ipl_vol, sizeof z->ipl_vol, (const void *)(ucb + 0x1C), 6);
    }
    return true;
#else
    (void)z;
    return false;
#endif
}

bool zpage_read(zpage *p) {
#ifdef __MVS__
    uintptr_t cvt = ptr31(rd32(0x10));
    uintptr_t asmvt;

    memset(p, 0, sizeof *p);
    if (cvt == 0)
        return false;
    asmvt = ptr31(rd32(cvt + 0x2C0));
    if (asmvt == 0)
        return false;
    p->asmvt = (uint32_t)asmvt;
    p->common_pds = (rd8(asmvt) & 0x80u) != 0;
    p->local_paging = (rd8(asmvt) & 0x20u) == 0;
    p->plpa_pds = (rd8(asmvt) & 0x08u) != 0;
    p->plpa_full = (rd8(asmvt) & 0x04u) != 0;
    p->common_full = (rd8(asmvt) & 0x02u) != 0;
    p->quick_start = (rd8(asmvt + 1) & 0x10u) != 0;
    p->warm_start = (rd8(asmvt + 1) & 0x08u) != 0;
    p->vio_journaling = (rd8(asmvt + 0xB8) & 0x10u) != 0;
    p->vio_ci = rd32(asmvt + 0x8C);
    return true;
#else
    (void)p;
    return false;
#endif
}

static uint16_t be16_at(const unsigned char *p) {
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t be32_at(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* Parse one 36-byte SSCT (iead400_v3r2 Table 348). */
bool zsubsys_parse(const unsigned char *ssct_bytes, size_t len, uint32_t addr,
                   const char *primary, zsubsys *out) {
    size_t n = 4;

    if (ssct_bytes == nullptr || out == nullptr || len < 36)
        return false;
    if (memcmp(ssct_bytes, "SSCT", 4) != 0)
        return false;
    *out = (zsubsys){};
    (void)memcpy(out->name, ssct_bytes + 8, 4);
    out->name[4] = '\0';
    while (n > 0 && out->name[n - 1] == ' ')
        out->name[--n] = '\0';
    if (out->name[0] == '\0')
        return false;
    out->ssct = addr;
    out->flg1 = ssct_bytes[12];
    out->ssid = ssct_bytes[13];
    out->ssvt = be32_at(ssct_bytes + 16) & 0x7FFFFFFFu;
    out->sscx = be32_at(ssct_bytes + 32) & 0x7FFFFFFFu;
    out->primary = (bool)(primary != nullptr && primary[0] != '\0' &&
                          strcmp(out->name, primary) == 0);
    return true;
}

bool zsubsys_read(zsubsys_list *out) {
#ifdef __MVS__
    uintptr_t cvt, jesct, cur;
    int guard = 0;

    *out = (zsubsys_list){};
    cvt = ptr31(rd32(0x10));
    if (cvt == 0)
        return false;
    jesct = ptr31(rd32(cvt + 0x128)); /* CVTJESCT (iead100) */
    if (jesct == 0)
        return false;
    ebcdic(out->primary, sizeof out->primary, (const void *)(jesct + 0x1C), 4);
    cur = ptr31(rd32(jesct + 0x18)); /* JESSSCT (iead300) */
    while (cur != 0 && guard++ < 512) {
        unsigned char raw[36];

        (void)memcpy(raw, (const void *)cur, sizeof raw);
        if (memcmp(raw, "SSCT", 4) != 0)
            break;
        if (out->nsub < ZSUBSYS_MAX) {
            if (zsubsys_parse(raw, sizeof raw, (uint32_t)cur, out->primary,
                              &out->sub[out->nsub]))
                out->nsub++;
        } else {
            out->truncated = true;
        }
        cur = ptr31(be32_at(raw + 4)); /* SSCTSCTA */
    }
    return true;
#else
    if (out != nullptr)
        *out = (zsubsys_list){};
    return false;
#endif
}

static void trim_copy(char *dst, size_t dstlen, const unsigned char *src,
                      size_t srclen) {
    size_t n = srclen;

    if (dstlen == 0)
        return;
    if (n >= dstlen)
        n = dstlen - 1;
    if (n > 0)
        (void)memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && dst[n - 1] == ' ')
        dst[--n] = '\0';
}

/* Parse LLT (iead300_v3r2 Table 577): 'LLT ' + 4B count + 45B entries. */
bool zlnklst_parse(const unsigned char *llt, size_t len, zlnklst *out) {
    uint32_t count;

    if (llt == nullptr || out == nullptr || len < 8)
        return false;
    if (memcmp(llt, "LLT ", 4) != 0)
        return false;
    *out = (zlnklst){};
    count = be32_at(llt + 4);
    for (uint32_t i = 0; i < count; i++) {
        size_t off = 8 + (size_t)i * 45;
        unsigned char dlen;

        if (off + 45 > len)
            break;
        dlen = llt[off];
        if (dlen == 0 || dlen > 44)
            dlen = 44;
        if (out->ndsn < ZLNKLST_MAX) {
            trim_copy(out->dsn[out->ndsn], sizeof out->dsn[0],
                      llt + off + 1, dlen);
            if (out->dsn[out->ndsn][0] != '\0')
                out->ndsn++;
        } else {
            out->truncated = true;
            break;
        }
    }
    return true;
}

bool zlnklst_read(zlnklst *out) {
#ifdef __MVS__
    uintptr_t cvt, llt;
    uint32_t count;

    *out = (zlnklst){};
    cvt = ptr31(rd32(0x10));
    if (cvt == 0)
        return false;
    llt = ptr31(rd32(cvt + 0x4DC)); /* CVTLLTA (iead100) */
    if (llt == 0 || memcmp((const void *)llt, "LLT ", 4) != 0)
        return false;
    count = rd32(llt + 4);
    if (count > 1024)
        count = 1024;
    return zlnklst_parse((const unsigned char *)llt, 8 + (size_t)count * 45,
                         out);
#else
    if (out != nullptr)
        *out = (zlnklst){};
    return false;
#endif
}

/* Parse SYMBT / SYMBT1 static symbol table (iead100_v3r2 Tables 56-58). */
bool zsym_parse(const unsigned char *tbl, size_t len, zsym_list *out) {
    bool is_v1, is_off;
    size_t hdr_len;
    uint16_t count;
    const unsigned char *area;

    if (tbl == nullptr || out == nullptr || len < 4)
        return false;
    *out = (zsym_list){};
    is_off = (tbl[0] & 0x02u) != 0; /* SYMBTPTRSAREOFFSETS */
    is_v1 = (tbl[1] & 0x01u) != 0;  /* SYMBTSYMBT1 */
    hdr_len = is_v1 ? 16 : 4;
    if (len < hdr_len)
        return false;
    count = is_v1 ? be16_at(tbl + 14) : be16_at(tbl + 2);
    area = tbl + hdr_len;
    for (uint16_t i = 0; i < count; i++) {
        size_t eoff = hdr_len + (size_t)i * 16;
        uint32_t sptr, slen, vptr, vlen;
        const unsigned char *sp, *vp;

        if (eoff + 16 > len)
            break;
        sptr = be32_at(tbl + eoff + 0);
        slen = be32_at(tbl + eoff + 4);
        vptr = be32_at(tbl + eoff + 8);
        vlen = be32_at(tbl + eoff + 12);
        if (is_off) {
            if (hdr_len + sptr + slen > len || hdr_len + vptr + vlen > len)
                continue;
            sp = area + sptr;
            vp = area + vptr;
        } else {
#ifdef __MVS__
            uintptr_t sa = ptr31(sptr);
            uintptr_t va = ptr31(vptr);

            if (sa == 0 || va == 0)
                continue;
            sp = (const unsigned char *)sa;
            vp = (const unsigned char *)va;
#else
            continue;
#endif
        }
        if (out->nsym < ZSYM_MAX) {
            trim_copy(out->sym[out->nsym].name,
                      sizeof out->sym[0].name, sp, slen);
            trim_copy(out->sym[out->nsym].value,
                      sizeof out->sym[0].value, vp, vlen);
            if (out->sym[out->nsym].name[0] != '\0')
                out->nsym++;
        } else {
            out->truncated = true;
            break;
        }
    }
    return true;
}

bool zsym_read(zsym_list *out) {
#ifdef __MVS__
    uintptr_t cvt, ecvt, symt;
    uint32_t tlen;

    *out = (zsym_list){};
    cvt = ptr31(rd32(0x10));
    if (cvt == 0)
        return false;
    ecvt = ptr31(rd32(cvt + 0x8C)); /* CVTECVT (iead100) */
    if (ecvt == 0)
        return false;
    symt = ptr31(rd32(ecvt + 0x128)); /* ECVTSYMT (iead100) */
    if (symt == 0)
        return false;
    /* Fullword immediately preceding ECVTSYMT is the contiguous area length
     * (iead100_v3r2 Table 56 note, p. 121). */
    tlen = rd32(symt - 4);
    if (tlen < 4 || tlen > 1024 * 1024)
        tlen = 65536;
    return zsym_parse((const unsigned char *)symt, tlen, out);
#else
    if (out != nullptr)
        *out = (zsym_list){};
    return false;
#endif
}

/* Parse CSVAPF REQUEST=LIST answer area (iead100_v3r2 Tables 572-573). */
bool zapf_parse(const unsigned char *ans, size_t len, zapf_list *out) {
    uint32_t nrec, off;

    if (ans == nullptr || out == nullptr || len < 16)
        return false;
    *out = (zapf_list){};
    nrec = be32_at(ans + 0); /* APFHNUMREC */
    off = be32_at(ans + 12); /* APFHOFF */
    for (uint32_t i = 0; i < nrec; i++) {
        uint16_t elen;
        unsigned char dlen;
        zapf_entry *e;

        if ((size_t)off + 54 > len)
            break;
        elen = be16_at(ans + off);
        if (elen < 54 || (size_t)off + elen > len)
            break;
        if (out->nentry < ZAPF_MAX) {
            e = &out->entry[out->nentry];
            dlen = ans[off + 2];
            if (dlen == 0 || dlen > 44)
                dlen = 44;
            e->sms = (bool)((ans[off + 3] & 0x80u) != 0);
            if (e->sms)
                (void)memcpy(e->vol, "*SMS*", 6);
            else
                trim_copy(e->vol, sizeof e->vol, ans + off + 4, 6);
            trim_copy(e->dsn, sizeof e->dsn, ans + off + 10, dlen);
            if (e->dsn[0] != '\0')
                out->nentry++;
        } else {
            out->truncated = true;
            break;
        }
        off += elen;
    }
    return true;
}

#ifdef __MVS__
static bool tcb_seen(const ztcb_list *l, uint32_t addr) {
    for (int i = 0; i < l->ntcb; i++)
        if (l->tcb[i].addr == addr)
            return true;
    return false;
}

static void tcb_read_prog(uintptr_t rb, char *dst, size_t len) {
    unsigned char stab1;
    uintptr_t cde;
    char tmp[9];

    dst[0] = '\0';
    if (rb == 0)
        return;
    /* RBSTAB1 (+0x0A): bits 0..2 == 000 indicates a PRB (Program RB). */
    stab1 = *(const unsigned char *)(rb + 0x0A);
    if ((stab1 & 0xE0u) != 0)
        return;
    cde = ptr31(rd32(rb + 0x0C));
    if (cde == 0)
        return;
    ebcdic(tmp, sizeof tmp, (const void *)(cde + 0x08), 8);
    for (size_t i = 0; tmp[i] != '\0'; i++) {
        unsigned char c = (unsigned char)tmp[i];

        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '@' ||
              c == '#' || c == '$' || c == '_' || c == '-'))
            return;
    }
    (void)snprintf(dst, len, "%s", tmp);
}

static void tcb_walk_dfs(ztcb_list *out, uintptr_t cur, int parent_idx,
                         int depth, uintptr_t psatold) {
    uintptr_t sib;

    if (cur == 0 || depth > 16)
        return;
    if (out->ntcb >= ZTCB_MAX) {
        out->truncated = true;
        return;
    }
    if (tcb_seen(out, (uint32_t)cur))
        return;

    int idx = out->ntcb++;
    ztcb *t = &out->tcb[idx];
    uintptr_t rb = ptr31(rd32(cur + 0x00));
    uintptr_t child = ptr31(rd32(cur + 0x88)); /* TCBLTC: first daughter */

    *t = (ztcb){};
    t->addr = (uint32_t)cur;
    t->parent_addr = (uint32_t)ptr31(rd32(cur + 0x84)); /* TCBOTC */
    t->rb = (uint32_t)rb;
    t->parent = parent_idx;
    t->depth = depth;
    t->key = (unsigned char)((*(const unsigned char *)(cur + 0x1C) >> 4) & 0x0F);
    t->flgs1 = *(const unsigned char *)(cur + 0x1D);
    t->current = cur == psatold;
    tcb_read_prog(rb, t->prog, sizeof t->prog);

    /* Walk daughter chain via TCBLTC -> TCBNTC. */
    for (sib = child; sib != 0 && out->ntcb < ZTCB_MAX;
         sib = ptr31(rd32(sib + 0x80))) {
        if (tcb_seen(out, (uint32_t)sib))
            break;
        tcb_walk_dfs(out, sib, idx, depth + 1, psatold);
    }
}
#endif

bool ztcb_read(ztcb_list *out) {
    memset(out, 0, sizeof *out);
#ifdef __MVS__
    uintptr_t ascb = ptr31(rd32(0x224));    /* PSAAOLD */
    uintptr_t psatold = ptr31(rd32(0x21C)); /* PSATOLD */
    uintptr_t asxb, root;

    if (ascb == 0)
        return false;
    asxb = ptr31(rd32(ascb + 0x6C)); /* ASCBASXB */
    if (asxb == 0)
        return false;
    root = ptr31(rd32(asxb + 0x04)); /* ASXBFTCB */
    if (root == 0)
        return false;
    tcb_walk_dfs(out, root, -1, 0, psatold);
    return out->ntcb > 0;
#else
    return false;
#endif
}
