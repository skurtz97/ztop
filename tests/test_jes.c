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

int main(void) {
    test_job_terse();
    test_dd_verbose();
    (void)puts("test_jes: ok");
    return 0;
}
