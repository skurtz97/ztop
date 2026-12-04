/**
 * @file test_sys.c
 * @brief The IPL decoder, against values read from a live SMCA.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "sys.h"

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

    (void)printf("test_sys: ok\n");
    return 0;
}
