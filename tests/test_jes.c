/**
 * @file test_jes.c
 * @brief Synthetic-byte tests for the SSI 80 JES2 parsers (src/jes.c).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "jes.h"

static void put_pad(unsigned char *dst, size_t n, const char *s) {
    size_t l = strlen(s);

    (void)memset(dst, ' ', n);
    if (l > n)
        l = n;
    (void)memcpy(dst, s, l);
}

static void test_job_terse(void) {
    unsigned char buf[160];
    jes_job j;

    (void)memset(buf, 0, sizeof buf);
    put_pad(buf + 4, 8, "MYJOB");
    put_pad(buf + 12, 8, "JOB00123");
    put_pad(buf + 28, 8, "A");
    put_pad(buf + 84, 8, "SKURTZ");
    put_pad(buf + 100, 8, "CBT");
    buf[134] = 14;  /* STAT_ONMAIN -> EXEC */
    buf[135] = 2;   /* STTRJHLD -> held */
    buf[136] = 3;   /* STTRJOB -> JOB */
    buf[140] = 0x41; /* STTRXCDE | STTRXNRM */
    buf[141] = 0x00;
    buf[142] = 0x00;
    buf[143] = 0x04; /* CC 0004 */

    assert(jes_parse_job_terse(buf, sizeof buf, &j));
    assert(strcmp(j.name, "MYJOB") == 0);
    assert(strcmp(j.jobid, "JOB00123") == 0);
    assert(strcmp(j.cls, "A") == 0);
    assert(strcmp(j.owner, "SKURTZ") == 0);
    assert(strcmp(j.sys, "CBT") == 0);
    assert(strcmp(j.phase, "EXEC") == 0);
    assert(strcmp(j.type, "JOB") == 0);
    assert(j.held);
    assert(!j.dup_held);
    assert(strcmp(j.rc, "CC 0004") == 0);

    /* System abend S0C4 */
    buf[140] = 0x85; /* STTRXAB | STTRXABN */
    buf[141] = 0x0C;
    buf[142] = 0x40;
    buf[143] = 0x00;
    assert(jes_parse_job_terse(buf, sizeof buf, &j));
    assert(strcmp(j.rc, "S0C4") == 0);

    /* Short buffer refused */
    assert(!jes_parse_job_terse(buf, 100, &j));
}

static void test_dd_verbose(void) {
    unsigned char buf[160];
    jes_dd d;

    (void)memset(buf, 0, sizeof buf);
    buf[4] = 0x40; /* STVSDSCL: line count valid */
    put_pad(buf + 6, 8, "PROC1");
    put_pad(buf + 14, 8, "STEP1");
    put_pad(buf + 22, 8, "JESMSGLG");
    buf[57] = 2;  /* STVSDSKY = 2 */
    buf[63] = 42; /* STVSLNCT = 42 */
    put_pad(buf + 80, 44, "SKURTZ.MYJOB.JOB00123.D0000002.JESMSGLG");

    assert(jes_parse_dd_verbose(buf, sizeof buf, &d));
    assert(strcmp(d.procstep, "PROC1") == 0);
    assert(strcmp(d.stepname, "STEP1") == 0);
    assert(strcmp(d.ddname, "JESMSGLG") == 0);
    assert(d.key == 2);
    assert(d.lines == 42);
    assert(strcmp(d.dsname, "SKURTZ.MYJOB.JOB00123.D0000002.JESMSGLG") == 0);

    /* Short buffer refused */
    assert(!jes_parse_dd_verbose(buf, 80, &d));
}

static void test_job_extended(void) {
    unsigned char tr[276];
    unsigned char j2[76];
    jes_job j;

    (void)memset(tr, 0, sizeof tr);
    put_pad(tr + 4, 8, "MYJOB");
    put_pad(tr + 12, 8, "JOB00999");
    put_pad(tr + 28, 8, "A");
    put_pad(tr + 84, 8, "SKURTZ");
    put_pad(tr + 100, 8, "CBT");
    put_pad(tr + 108, 8, "CBT");
    tr[134] = 14; /* EXEC */
    tr[135] = 1;  /* not held */
    tr[136] = 3;  /* JOB */
    tr[137] = 11; /* STTRPRIO */
    put_pad(tr + 152, 8, "0.0125");
    tr[235] = 3; /* STTRSPAC = 3 TGs */
    /* STTRXTS: 2026-12-04 00:00:00 UTC -> ~0x00E3AD800000 */
    tr[236] = 0x00;
    tr[237] = 0xE3;
    tr[238] = 0xAD;
    tr[239] = 0x80;
    put_pad(tr + 248, 8, "SKURTZ");
    put_pad(tr + 256, 20, "STEPHEN KURTZ");

    assert(jes_parse_job_terse(tr, sizeof tr, &j));
    assert(j.prio == 11);
    assert(strcmp(j.mem, "CBT") == 0);
    assert(strcmp(j.spool_pct, "0.0125") == 0);
    assert(j.spool_tg == 3);
    assert(j.start_ts[0] != '\0' && strncmp(j.start_ts, "2026-", 5) == 0);
    assert(strcmp(j.sub_user, "SKURTZ") == 0);
    assert(strcmp(j.prog_name, "STEPHEN KURTZ") == 0);

    /* STATJ2TR input start timestamp (2026 day 264, 17:02:47). */
    (void)memset(j2, 0, sizeof j2);
    j2[60] = 0x00;
    j2[61] = 0x5D;
    j2[62] = 0xA3;
    j2[63] = 0xA8; /* 6136744 hundredths -> 17:02:47 */
    j2[64] = 0x01;
    j2[65] = 0x26;
    j2[66] = 0x26;
    j2[67] = 0x4F; /* 2026 day 264 -> 2026-09-21 */
    jes_parse_job_j2(j2, sizeof j2, &j);
    assert(strcmp(j.input_ts, "2026-09-21 17:02:47") == 0);
}

int main(void) {
    test_job_terse();
    test_job_extended();
    test_dd_verbose();
    (void)puts("test_jes: ok");
    return 0;
}
