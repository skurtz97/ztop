/**
 * @file jes.c
 * @brief JES2 Extended Status (SSI 80), Job Modify (SSI 85), and SDSB browse.
 *
 * All offsets are from z/OS MVS Data Areas Vol 4 (GA32-0938 / iead400_v3r2):
 *   - SSOB (Table 385), SSIB (Table 368), STAT / IAZSSST (Table 408),
 *     STATJQ (Table 412), STATJQHD (Table 413), STATJQTR (Table 414),
 *     STATVO (Table 443), STATSVHD (Table 444), STATSEVB (Table 445).
 * Spool Data Set Browse via SUBSYS=JES2,'ACTIVE=YES' is from z/OS JES
 * Application Programming (SA32-0985 / hasc300_v3r2, ch. 2 pp. 3-4).
 */
#include "jes.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef __MVS__
static_assert(offsetof(zssi_req, ptr) == 4, "zssi_req.ptr");
static_assert(offsetof(zssi_req, act) == 8, "zssi_req.act");
static_assert(offsetof(zssi_req, jobid) == 12, "zssi_req.jobid");
static_assert(offsetof(zssi_req, rc) == 20, "zssi_req.rc");
static_assert(offsetof(zssi_req, ssob_rc) == 24, "zssi_req.ssob_rc");
static_assert(offsetof(zssi_req, rsn) == 28, "zssi_req.rsn");
static_assert(offsetof(zssi_req, rbptr) == 32, "zssi_req.rbptr");
static_assert(offsetof(zssi_req, save) == 40, "zssi_req.save");
static_assert(offsetof(zssi_req, ret) == 184, "zssi_req.ret");
static_assert(offsetof(zssi_req, regs) == 192, "zssi_req.regs");
#endif

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void copy_trim(char *dst, size_t dstlen, const unsigned char *src,
                      size_t srclen) {
    size_t n = srclen;

    if (dstlen == 0)
        return;
    if (n >= dstlen)
        n = dstlen - 1;
    (void)memcpy(dst, src, n);
    dst[n] = '\0';
    for (size_t i = 0; i < n; i++)
        if (dst[i] == '\0') {
            n = i;
            break;
        }
    while (n > 0 && dst[n - 1] == ' ')
        n--;
    dst[n] = '\0';
}

/* STAT_ phase values (iead400_v3r2 Table 408, STATPHAZ). */
static const char *phase_name(unsigned char ph) {
    switch (ph) {
    case 128:
        return "INPUT";
    case 129:
        return "WTCONV";
    case 130:
        return "CONV";
    case 6:
        return "WTSETUP";
    case 131:
        return "SETUP";
    case 13:
        return "WAIT";
    case 14:
        return "EXEC";
    case 132:
        return "SPIN";
    case 133:
        return "WTOUT";
    case 17:
        return "OUTPUT";
    case 20:
        return "HARDCOPY";
    case 134:
        return "WTPURGE";
    case 135:
        return "PURGE";
    case 136:
        return "RECV";
    case 137:
        return "WTXMIT";
    case 138:
        return "XMIT";
    default:
        return "OTHER";
    }
}

/* Decode STTRMXRC (iead400_v3r2 Table 414, offset 140). */
static void decode_rc(const unsigned char *p, char *buf, size_t len) {
    unsigned char ind = p[0];
    uint32_t cc = ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];

    if ((ind & 0x80u) != 0) {
        unsigned sys = (cc >> 12) & 0xFFFu;
        unsigned usr = cc & 0xFFFu;

        if (sys != 0)
            (void)snprintf(buf, len, "S%03X", sys);
        else
            (void)snprintf(buf, len, "U%04u", usr);
        return;
    }
    if ((ind & 0x40u) != 0) {
        (void)snprintf(buf, len, "CC %04u", cc & 0xFFFu);
        return;
    }
    switch (ind & 0x0Fu) {
    case 3:
        (void)snprintf(buf, len, "JCL ERR");
        break;
    case 4:
        (void)snprintf(buf, len, "CANCEL");
        break;
    case 6:
        (void)snprintf(buf, len, "CNV ABND");
        break;
    case 7:
        (void)snprintf(buf, len, "SEC ERR");
        break;
    case 9:
        (void)snprintf(buf, len, "CNV ERR");
        break;
    case 10:
        (void)snprintf(buf, len, "SYS FAIL");
        break;
    case 11:
        (void)snprintf(buf, len, "FLUSH");
        break;
    default:
        buf[0] = '\0';
        break;
    }
}

/* Decode first 6 bytes of STCKE (bit 47 = 4096 us) to YYYY-MM-DD HH:MM:SS. */
static void decode_stcke6(const unsigned char *p, char *buf, size_t len) {
    uint64_t v = 0;
    uint64_t secs1900;
    time_t unix_t;
    struct tm tm;

    buf[0] = '\0';
    for (int i = 0; i < 6; i++)
        v = (v << 8) | p[i];
    if (v == 0)
        return;
    /* 1 unit = 4096 us; 2208988800 s between 1900-01-01 and 1970-01-01. */
    secs1900 = (v * 4096ULL) / 1000000ULL;
    if (secs1900 < 2208988800ULL)
        return;
    unix_t = (time_t)(secs1900 - 2208988800ULL);
    if (localtime_r(&unix_t, &tm) == nullptr)
        return;
    (void)snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d",
                   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                   tm.tm_min, tm.tm_sec);
}

/* Decode packed 0CYYDDDF date + hundredths-of-sec time (STATJ2TR STJ2RTS). */
static void decode_j2_ts(uint32_t date, uint32_t hund, char *buf, size_t len) {
    static const unsigned mdays[12] = {31, 28, 31, 30, 31, 30,
                                       31, 31, 30, 31, 30, 31};
    unsigned century = (date >> 24) & 0xFu;
    unsigned yy = ((date >> 20) & 0xFu) * 10u + ((date >> 16) & 0xFu);
    unsigned ddd = ((date >> 12) & 0xFu) * 100u + ((date >> 8) & 0xFu) * 10u +
                   ((date >> 4) & 0xFu);
    unsigned year, leap, secs, month, day;

    buf[0] = '\0';
    if (date == 0 || century > 1 || ddd == 0 || ddd > 366)
        return;
    year = (century == 1 ? 2000u : 1900u) + yy;
    leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 1u : 0u;
    if (ddd > 365 + leap)
        return;
    secs = hund / 100u;
    if (secs >= 24u * 3600u)
        return;
    day = ddd;
    for (month = 0; month < 12; month++) {
        unsigned mlen = mdays[month] + (month == 1 ? leap : 0);

        if (day <= mlen)
            break;
        day -= mlen;
    }
    (void)snprintf(buf, len, "%04u-%02u-%02u %02u:%02u:%02u", year, month + 1,
                   day, secs / 3600u, (secs / 60u) % 60u, secs % 60u);
}

bool jes_parse_job_terse(const unsigned char *tr, size_t len, jes_job *out) {
    static const char *const types[] = {"?", "STC", "TSU", "JOB", "APPC", "GRP"};
    unsigned char jtyp;

    if (tr == nullptr || out == nullptr || len < 144)
        return false;
    *out = (jes_job){};
    out->spool_tg = -1;
    copy_trim(out->name, sizeof out->name, tr + 4, 8);
    copy_trim(out->jobid, sizeof out->jobid, tr + 12, 8);
    copy_trim(out->cls, sizeof out->cls, tr + 28, 8);
    copy_trim(out->owner, sizeof out->owner, tr + 84, 8);
    copy_trim(out->sys, sizeof out->sys, tr + 100, 8);
    copy_trim(out->mem, sizeof out->mem, tr + 108, 8);
    (void)snprintf(out->phase, sizeof out->phase, "%s", phase_name(tr[134]));
    out->held = (bool)(tr[135] == 2 || tr[135] == 3);
    out->dup_held = (bool)(tr[135] == 3);
    jtyp = tr[136];
    (void)snprintf(out->type, sizeof out->type, "%s",
                   jtyp < 6 ? types[jtyp] : "?");
    out->prio = tr[137];
    decode_rc(tr + 140, out->rc, sizeof out->rc);
    if (len >= 148)
        out->qpos = be32(tr + 144);
    if (len >= 160)
        copy_trim(out->spool_pct, sizeof out->spool_pct, tr + 152, 8);
    if (len >= 236)
        out->spool_tg = (int)be32(tr + 232);
    if (len >= 242)
        decode_stcke6(tr + 236, out->start_ts, sizeof out->start_ts);
    if (len >= 248)
        decode_stcke6(tr + 242, out->end_ts, sizeof out->end_ts);
    if (len >= 256)
        copy_trim(out->sub_user, sizeof out->sub_user, tr + 248, 8);
    if (len >= 276)
        copy_trim(out->prog_name, sizeof out->prog_name, tr + 256, 20);
    return out->jobid[0] != '\0';
}

void jes_parse_job_j2(const unsigned char *j2, size_t len, jes_job *out) {
    if (j2 == nullptr || out == nullptr || len < 68)
        return;
    decode_j2_ts(be32(j2 + 64), be32(j2 + 60), out->input_ts,
                 sizeof out->input_ts);
}

bool jes_parse_dd_verbose(const unsigned char *sv, size_t len, jes_dd *out) {
    if (sv == nullptr || out == nullptr || len < 124)
        return false;
    *out = (jes_dd){};
    copy_trim(out->procstep, sizeof out->procstep, sv + 6, 8);
    copy_trim(out->stepname, sizeof out->stepname, sv + 14, 8);
    copy_trim(out->ddname, sizeof out->ddname, sv + 22, 8);
    out->key = be32(sv + 54);
    out->lines = (sv[4] & 0x40u) != 0 ? be32(sv + 60) : 0;
    copy_trim(out->dsname, sizeof out->dsname, sv + 80, 44);
    return out->dsname[0] != '\0';
}

#ifdef __MVS__

static uint16_t be16(const unsigned char *p) {
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static void put16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)((v >> 8) & 0xFFu);
    p[1] = (unsigned char)(v & 0xFFu);
}

static void put32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)((v >> 24) & 0xFFu);
    p[1] = (unsigned char)((v >> 16) & 0xFFu);
    p[2] = (unsigned char)((v >> 8) & 0xFFu);
    p[3] = (unsigned char)(v & 0xFFu);
}

/* Pad an EBCDIC string with spaces into a fixed-length field. */
static void pad_ebcdic(unsigned char *dst, size_t n, const char *src) {
    size_t slen = strlen(src);

    (void)memset(dst, ' ', n);
    if (slen > n)
        slen = n;
    (void)memcpy(dst, src, slen);
}

/* Offsets in w->buf for SSI 80 (SSOB at +0, STAT at +32). */
enum {
    SSI80_SSOB = 0,
    SSI80_STAT = 32,
    SSI80_STAT_LEN = 0x21C, /* STATSIZE (iead400_v3r2 Table 408) */
};

static int ssi80_call(jes_work *w, unsigned char stat_type, const char *jobid,
                      int *ssob_rc, unsigned char *stat_rsn) {
    unsigned char *ssob = w->buf + SSI80_SSOB;
    unsigned char *st = w->buf + SSI80_STAT;

    if (stat_type != 3) {
        (void)memset(w->buf, 0, SSI80_STAT + SSI80_STAT_LEN);
        (void)memcpy(ssob + 0, "SSOB", 4);
        put16(ssob + 4, 28); /* SSOBHSIZ */
        put16(ssob + 6, 80); /* SSOBSTAT */
        put32(ssob + 16, zssi_addr(st));
        put16(st + 0, SSI80_STAT_LEN);
        (void)memcpy(st + 2, "STAT", 4);
        put16(st + 6, 0x0600); /* STATV060: supports STATDLST */
        if (jobid != nullptr && jobid[0] != '\0') {
            st[24] = 0x10; /* STATSJBI */
            pad_ebcdic(st + 38, 8, jobid);
            pad_ebcdic(st + 46, 8, jobid);
        }
    }
    st[12] = stat_type;
    w->req = (zssi_req){};
    w->req.op = ZSSI_REQ;
    w->req.ptr = zssi_addr(ssob);
    (void)zssi(&w->req);
    if (ssob_rc != nullptr)
        *ssob_rc = (int)be32(ssob + 12);
    if (stat_rsn != nullptr)
        *stat_rsn = st[10];
    return w->req.rc;
}

static const unsigned char *addr31(uint32_t a) {
    if (a == 0 || (a & 0x80000000u) != 0)
        return nullptr;
    return (const unsigned char *)(uintptr_t)a;
}

bool jes_list_jobs(jes_work *w, jes_job_list *out) {
    int rc, ssob_rc = 0;
    unsigned char rsn = 0;
    uint32_t jq_addr;
    int guard = 0;

    *out = (jes_job_list){};
    if (w == nullptr) {
        (void)snprintf(out->err, sizeof out->err, "no 31-bit work area");
        return false;
    }
    rc = ssi80_call(w, 1 /* STATTERS */, nullptr, &ssob_rc, &rsn);
    if (rc != 0 || ssob_rc != 0) {
        (void)ssi80_call(w, 3 /* STATMEM */, nullptr, nullptr, nullptr);
        (void)snprintf(out->err, sizeof out->err,
                       "SSI 80 failed: rc %d ssob %d rsn %u", rc, ssob_rc,
                       (unsigned)rsn);
        return false;
    }
    jq_addr = be32(w->buf + SSI80_STAT + 0xD4); /* STATJOBF */
    while (jq_addr != 0 && guard++ < 4096) {
        const unsigned char *jq = addr31(jq_addr);
        uint16_t ohdr, total;
        size_t pos;

        if (jq == nullptr)
            break;
        ohdr = be16(jq + 4);
        total = be16(jq + ohdr);
        pos = (size_t)ohdr + 4;
        jes_job *cur_job = nullptr;
        while (pos + 4 <= (size_t)ohdr + total) {
            uint16_t slen = be16(jq + pos);
            unsigned char stype = jq[pos + 2];

            if (slen < 4 || pos + slen > (size_t)ohdr + total)
                break;
            if (stype == 0x01 /* STTRTERS */) {
                if (out->njob < JES_MAX_JOBS) {
                    if (jes_parse_job_terse(jq + pos, slen,
                                            &out->job[out->njob])) {
                        cur_job = &out->job[out->njob];
                        out->njob++;
                    }
                } else {
                    out->truncated = true;
                }
            } else if (stype == 0x02 /* STJ2TERS */ && cur_job != nullptr) {
                jes_parse_job_j2(jq + pos, slen, cur_job);
            }
            pos += slen;
        }
        jq_addr = be32(jq + 8); /* STJQNEXT */
    }
    (void)ssi80_call(w, 3 /* STATMEM */, nullptr, nullptr, nullptr);
    return true;
}

bool jes_list_dds(jes_work *w, const char *jobid, jes_dd_list *out) {
    int rc, ssob_rc = 0;
    unsigned char rsn = 0;
    uint32_t jq_addr;

    *out = (jes_dd_list){};
    if (w == nullptr || jobid == nullptr || jobid[0] == '\0') {
        (void)snprintf(out->err, sizeof out->err, "no job selected");
        return false;
    }
    rc = ssi80_call(w, 6 /* STATDLST */, jobid, &ssob_rc, &rsn);
    if (rc != 0 || ssob_rc != 0) {
        (void)ssi80_call(w, 3 /* STATMEM */, nullptr, nullptr, nullptr);
        (void)snprintf(out->err, sizeof out->err,
                       "SSI 80 DLST failed: rc %d ssob %d rsn %u", rc, ssob_rc,
                       (unsigned)rsn);
        return false;
    }
    jq_addr = be32(w->buf + SSI80_STAT + 0xD4);
    if (jq_addr != 0) {
        const unsigned char *jq = addr31(jq_addr);
        uint32_t vo_addr = jq != nullptr ? be32(jq + 24) : 0; /* STJQSVRB */
        int guard = 0;

        while (vo_addr != 0 && guard++ < 1024) {
            const unsigned char *vo = addr31(vo_addr);
            uint16_t ohdr, total;
            size_t pos;

            if (vo == nullptr)
                break;
            ohdr = be16(vo + 4);
            total = be16(vo + ohdr);
            pos = (size_t)ohdr + 4;
            while (pos + 4 <= (size_t)ohdr + total) {
                uint16_t slen = be16(vo + pos);
                unsigned char stype = vo[pos + 2];

                if (slen < 4 || pos + slen > (size_t)ohdr + total)
                    break;
                if (stype == 0x61 /* STVSVRBO */) {
                    if (out->ndd < JES_MAX_DDS) {
                        if (jes_parse_dd_verbose(vo + pos, slen,
                                                 &out->dd[out->ndd]))
                            out->ndd++;
                    } else {
                        out->truncated = true;
                    }
                    break;
                }
                pos += slen;
            }
            vo_addr = be32(vo + 12); /* STVOJNXT */
        }
    }
    (void)ssi80_call(w, 3 /* STATMEM */, nullptr, nullptr, nullptr);
    return true;
}

/* Build a single SVC 99 text unit at *off, advancing *off. */
static unsigned tu_add(unsigned char *base, size_t *off, uint16_t key,
                       const void *val, uint16_t vlen) {
    unsigned char *p = base + *off;
    unsigned addr = zssi_addr(p);

    put16(p + 0, key);
    put16(p + 2, 1);
    put16(p + 4, vlen);
    (void)memcpy(p + 6, val, vlen);
    *off += (size_t)(6 + vlen);
    if ((*off & 1u) != 0)
        (*off)++;
    return addr;
}

/* Build a DALBRTKN (0x006E, #=7, IAZBTOKP, 293 bytes, iead200_v3r2 p.96)
 * text unit for JES2 Spool Data Set Browse (hasc300_v3r2 ch. 2). */
static unsigned tu_add_brtkn(unsigned char *base, size_t *off) {
    unsigned char *p = base + *off;
    unsigned addr = zssi_addr(p);
    unsigned char *b = p + 4; /* IAZBTOKP starts after KEY(2)+NUM(2) */

    put16(p + 0, 0x006Eu); /* DALBRTKN */
    put16(p + 2, 7u);      /* S99TUNUM = 7 subparameters */
    (void)memset(b, 0, 293);
    put16(b + 0, 4u);                        /* BTOKPL1 */
    (void)memcpy(b + 2, "BTOK", 4);          /* BTOKID */
    put16(b + 6, 2u);                        /* BTOKPL2 */
    b[8] = 0;                                /* BTOKTYPE = BTOKBRWS (0) */
    b[9] = 3;                                /* BTOKVERS = BTOKVRNM (3) */
    put16(b + 10, 4u);                       /* BTOKPL3 */
    /* b+12..15 BTOKIOTP = 0: locate by DALDSNAM */
    put16(b + 16, 4u);                       /* BTOKPL4 */
    /* b+18..21 BTOKJKEY = 0: locate by DALDSNAM */
    put16(b + 22, 2u);                       /* BTOKPL5 */
    put16(b + 24, 0xFFFFu);                  /* BTOKASID = X'FFFF' (active) */
    put16(b + 26, 8u);                       /* BTOKPL6 */
    (void)memset(b + 28, ' ', 8);            /* BTOKRCID = blanks */
    put16(b + 36, 255u);                     /* BTOKPL7 */
    /* b+38 BTOKLSDL = 0, b+39..292 BTOKLSDA = 0 */
    *off += 4u + 293u;
    if ((*off & 1u) != 0)
        (*off)++;
    return addr;
}

bool jes_read_spool(jes_work *w, const char *dsname, jes_spool *out) {
    unsigned char *rb;
    unsigned char *tplist;
    size_t off;
    size_t dsnlen;
    unsigned char shr = 0x08;
    unsigned char rtdd[8];
    unsigned tu[5];
    size_t rtdd_off;
    char ddname[9];
    char path[24];
    FILE *f;

    *out = (jes_spool){};
    if (w == nullptr || dsname == nullptr || dsname[0] == '\0') {
        (void)snprintf(out->err, sizeof out->err, "no spool dataset selected");
        return false;
    }
    dsnlen = strlen(dsname);
    if (dsnlen > 44)
        dsnlen = 44;
    (void)memset(w->buf, 0, 512);
    rb = w->buf;           /* +0: S99RB (20 bytes) */
    tplist = w->buf + 32;  /* +32: up to 8 text-unit pointers (32 bytes) */
    off = 64;              /* +64: text units */
    (void)memset(rtdd, ' ', sizeof rtdd);

    tu[0] = tu_add(w->buf, &off, 0x0002 /* DALDSNAM */, dsname,
                   (uint16_t)dsnlen);
    tu[1] = tu_add(w->buf, &off, 0x0004 /* DALSTATS */, &shr, 1);
    tu[2] = tu_add(w->buf, &off, 0x0075 /* DALUASSR */, "JES2", 4);
    tu[3] = tu_add_brtkn(w->buf, &off);
    rtdd_off = off;
    tu[4] = tu_add(w->buf, &off, 0x0055 /* DALRTDDN */, rtdd, 8);
    for (int i = 0; i < 5; i++)
        put32(tplist + (size_t)i * 4, tu[i] | (i == 4 ? 0x80000000u : 0u));

    rb[0] = 20;   /* S99RBLN */
    rb[1] = 0x01; /* S99VRBAL (allocate) */
    put32(rb + 8, zssi_addr(tplist));
    w->req = (zssi_req){};
    w->req.op = ZSSI_DYN;
    w->req.ptr = zssi_addr(rb);
    (void)zssi(&w->req);
    if (w->req.rc != 0) {
        (void)snprintf(out->err, sizeof out->err,
                       "DYNALLOC failed: rc %d err %04X info %04X", w->req.rc,
                       (unsigned)be16(rb + 4), (unsigned)be16(rb + 6));
        return false;
    }
    copy_trim(ddname, sizeof ddname, w->buf + rtdd_off + 6,
              be16(w->buf + rtdd_off + 4));
    (void)snprintf(path, sizeof path, "//DD:%s", ddname);
    f = fopen(path, "r");
    if (f == nullptr) {
        (void)snprintf(out->err, sizeof out->err, "cannot open %s", path);
    } else {
        char buf[JES_SPOOL_COLS];

        while (fgets(buf, (int)sizeof buf, f) != nullptr) {
            size_t n = strlen(buf);

            while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
                buf[--n] = '\0';
            if (out->nline < JES_SPOOL_LINES) {
                (void)memcpy(out->line[out->nline], buf, n + 1);
                out->nline++;
            } else {
                out->truncated = true;
                break;
            }
        }
        (void)fclose(f);
    }
    /* Always unallocate the returned DD. */
    (void)memset(w->buf, 0, 128);
    off = 64;
    tu[0] = tu_add(w->buf, &off, 0x0001 /* DUNDDNAM */, ddname,
                   (uint16_t)strlen(ddname));
    put32(tplist, tu[0] | 0x80000000u);
    rb[0] = 20;
    rb[1] = 0x02; /* S99VRBUN (unallocate) */
    put32(rb + 8, zssi_addr(tplist));
    w->req = (zssi_req){};
    w->req.op = ZSSI_DYN;
    w->req.ptr = zssi_addr(rb);
    (void)zssi(&w->req);
    return f != nullptr;
}

bool jes_modify_job(jes_work *w, const char *jobid, int act, char *msg,
                    size_t mlen) {
    const char *verb = act == ZSSI_HOLD      ? "held"
                       : act == ZSSI_RELEASE ? "released"
                       : act == ZSSI_CANCEL  ? "cancelled"
                       : act == ZSSI_PURGE   ? "purged"
                                             : "modified";

    if (w == nullptr || jobid == nullptr || jobid[0] == '\0') {
        (void)snprintf(msg, mlen, "no job selected");
        return false;
    }
    (void)memset(w->buf, 0, sizeof w->buf);
    w->req = (zssi_req){};
    w->req.op = ZSSI_MOD;
    w->req.ptr = zssi_addr(w->buf);
    w->req.act = act;
    pad_ebcdic((unsigned char *)w->req.jobid, 8, jobid);
    (void)zssi(&w->req);
    if (w->req.rc != 0 || w->req.ssob_rc != 0) {
        (void)snprintf(msg, mlen, "SSI 85 %s %s: rc %d ssob %d rsn %d", verb,
                       jobid, w->req.rc, w->req.ssob_rc, w->req.rsn);
        return false;
    }
    (void)snprintf(msg, mlen, "%s %s", verb, jobid);
    return true;
}

#else

int zssi(zssi_req *req) {
    if (req != nullptr)
        req->rc = 4;
    return 4;
}

bool jes_list_jobs(jes_work *w, jes_job_list *out) {
    (void)w;
    *out = (jes_job_list){};
    (void)snprintf(out->err, sizeof out->err, "spool: z/OS only");
    return false;
}

bool jes_list_dds(jes_work *w, const char *jobid, jes_dd_list *out) {
    (void)w;
    (void)jobid;
    *out = (jes_dd_list){};
    (void)snprintf(out->err, sizeof out->err, "spool: z/OS only");
    return false;
}

bool jes_read_spool(jes_work *w, const char *dsname, jes_spool *out) {
    (void)w;
    (void)dsname;
    *out = (jes_spool){};
    (void)snprintf(out->err, sizeof out->err, "spool: z/OS only");
    return false;
}

bool jes_modify_job(jes_work *w, const char *jobid, int act, char *msg,
                    size_t mlen) {
    (void)w;
    (void)jobid;
    (void)act;
    (void)snprintf(msg, mlen, "spool: z/OS only");
    return false;
}

#endif
