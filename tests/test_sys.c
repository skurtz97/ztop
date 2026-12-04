/**
 * @file test_sys.c
 * @brief The IPL decoder, against values read from a live SMCA.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "zsys.h"

static void test_subsys(void) {
    unsigned char raw[36];
    zsubsys s;

    (void)memset(raw, 0, sizeof raw);
    (void)memcpy(raw + 0, "SSCT", 4);
    (void)memcpy(raw + 8, "JES2", 4);
    raw[12] = 0x20; /* SSCTARDR */
    raw[13] = 0x02; /* SSCTJES2 */
    raw[16] = 0x00;
    raw[17] = 0x9A;
    raw[18] = 0x10;
    raw[19] = 0x00; /* SSCTSSVT */
    raw[32] = 0x01;
    raw[33] = 0x23;
    raw[34] = 0x45;
    raw[35] = 0x60; /* SSCTSCTX */

    assert(zsubsys_parse(raw, sizeof raw, 0x00801234u, "JES2", &s));
    assert(strcmp(s.name, "JES2") == 0);
    assert(s.ssct == 0x00801234u);
    assert(s.ssvt == 0x009A1000u);
    assert(s.sscx == 0x01234560u);
    assert(s.ssid == 2);
    assert(s.flg1 == 0x20);
    assert(s.primary);

    /* Bad eyecatcher or short buffer refused. */
    raw[0] = 'X';
    assert(!zsubsys_parse(raw, sizeof raw, 0x1000u, "JES2", &s));
    assert(!zsubsys_parse(raw, 20, 0x1000u, "JES2", &s));
}

static void test_lnklst_sym_apf(void) {
    /* LLT: 1 entry "SYS1.LINKLIB" */
    unsigned char llt[8 + 45];
    zlnklst ll;

    (void)memset(llt, ' ', sizeof llt);
    (void)memcpy(llt, "LLT ", 4);
    llt[4] = 0;
    llt[5] = 0;
    llt[6] = 0;
    llt[7] = 1;
    llt[8] = 12;
    (void)memcpy(llt + 9, "SYS1.LINKLIB", 12);
    assert(zlnklst_parse(llt, sizeof llt, &ll));
    assert(ll.ndsn == 1 && strcmp(ll.dsn[0], "SYS1.LINKLIB") == 0);

    /* SYMBT (offset mode): 1 entry "&SYSNAME." -> "CBT" */
    unsigned char sym[64];
    zsym_list sl;

    (void)memset(sym, 0, sizeof sym);
    sym[0] = 0x02; /* SYMBTPTRSAREOFFSETS */
    sym[3] = 1;    /* 1 symbol */
    /* SYMBTE at +4: name at area+16 (len 9), val at area+28 (len 3) */
    sym[4 + 3] = 16;
    sym[4 + 7] = 9;
    sym[4 + 11] = 28;
    sym[4 + 15] = 3;
    (void)memcpy(sym + 4 + 16, "&SYSNAME.", 9);
    (void)memcpy(sym + 4 + 28, "CBT", 3);
    assert(zsym_parse(sym, sizeof sym, &sl));
    assert(sl.nsym == 1);
    assert(strcmp(sl.sym[0].name, "&SYSNAME.") == 0);
    assert(strcmp(sl.sym[0].value, "CBT") == 0);

    /* APF answer area: 2 entries (SMS + volume) */
    unsigned char apf[16 + 56 * 2];
    zapf_list al;

    (void)memset(apf, 0, sizeof apf);
    apf[3] = 2;  /* APFHNUMREC = 2 */
    apf[15] = 16;/* APFHOFF = 16 */
    /* Entry 0: SMS-managed SYS1.LINKLIB */
    apf[16 + 1] = 56;
    apf[16 + 2] = 12;
    apf[16 + 3] = 0x80;
    (void)memcpy(apf + 16 + 10, "SYS1.LINKLIB", 12);
    /* Entry 1: volume Z31RES SYS1.MIGLIB */
    apf[72 + 1] = 56;
    apf[72 + 2] = 11;
    (void)memcpy(apf + 72 + 4, "Z31RES", 6);
    (void)memcpy(apf + 72 + 10, "SYS1.MIGLIB", 11);
    assert(zapf_parse(apf, sizeof apf, &al));
    assert(al.nentry == 2);
    assert(al.entry[0].sms && strcmp(al.entry[0].vol, "*SMS*") == 0);
    assert(strcmp(al.entry[0].dsn, "SYS1.LINKLIB") == 0);
    assert(!al.entry[1].sms && strcmp(al.entry[1].vol, "Z31RES") == 0);
    assert(strcmp(al.entry[1].dsn, "SYS1.MIGLIB") == 0);
}

int main(void) {
    zipl z;

    /* CBT, IPLed at 17:02:47 on 21 September 2026 (day 264). */
    assert(zipl_decode(0x0126264Fu, 6136760u, &z));
    assert(z.year == 2026 && z.month == 9 && z.day == 21);
    assert(z.hour == 17 && z.minute == 2 && z.second == 47);

    /* 1926, day 260 (17 September), and 2024, day 260 (16 September):
     * the century nibble and the leap year both move the answer. */
    assert(zipl_decode(0x0026260Fu, 0u, &z));
    assert(z.year == 1926 && z.month == 9 && z.day == 17);
    assert(zipl_decode(0x0124260Fu, 0u, &z));
    assert(z.year == 2024 && z.month == 9 && z.day == 16);

    /* 23:59:59.99 is the last second of the day. */
    assert(zipl_decode(0x0126264Fu, 8639999u, &z));
    assert(z.hour == 23 && z.minute == 59 && z.second == 59);

    /* Out of range: century 2, day 0, day 366 in a common year, 24:00. */
    assert(!zipl_decode(0x0226264Fu, 0u, &z));
    assert(!zipl_decode(0x0126000Fu, 0u, &z));
    assert(!zipl_decode(0x0126366Fu, 0u, &z));
    assert(!zipl_decode(0x0126264Fu, 8640000u, &z));

    test_subsys();
    test_lnklst_sym_apf();

    /* PCCACPID parsing and IBM Z machine model lookup. */
    {
        char ser[7], typ[5];

        assert(zsys_parse_cpuid("FF0123453932", ser, sizeof ser, typ,
                                sizeof typ));
        assert(strcmp(ser, "012345") == 0);
        assert(strcmp(typ, "3932") == 0);
        assert(strcmp(zsys_model_name(typ), "IBM z16") == 0);
        assert(strcmp(zsys_model_name("8561"), "IBM z15") == 0);
        assert(strcmp(zsys_model_name("9999"), "") == 0);
        assert(!zsys_parse_cpuid("SHORT", ser, sizeof ser, typ, sizeof typ));
    }

    /* Umbrella header capability query. */
    {
        zsys_caps caps;

        zsys_get_caps(&caps);
        assert(strcmp(caps.version, ZSYS_VERSION_STR) == 0);
    }

    (void)printf("test_sys: ok\n");
    return 0;
}
