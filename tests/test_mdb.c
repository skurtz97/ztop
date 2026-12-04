/**
 * @file test_mdb.c
 * @brief The message-block walk, against blocks built byte by byte.
 *
 * The shape is the one IEAVM105 documents: a 12-byte header, then objects
 * of two bytes of length and two of type.  A general object carries the
 * job name at +48 and a text object its line at +9.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mdb.h"

/** A general object: 56 bytes, job name at +48. */
static void put_general(unsigned char *p, const char *job) {
    p[0] = 0;
    p[1] = 56;
    p[2] = 0;
    p[3] = 1;
    (void)memset(p + 48, ' ', 8);
    (void)memcpy(p + 48, job, strlen(job));
}

/** A text object: MDBTMSGT starts at +10 (MDBTMBOB = X'A', IEAVM105). */
static void put_text(unsigned char *p, const char *line) {
    int n = (int)strlen(line);

    p[0] = (unsigned char)((10 + n) >> 8);
    p[1] = (unsigned char)(10 + n);
    p[2] = 0;
    p[3] = 4;
    (void)memcpy(p + 10, line, (size_t)n);
}

struct mlctx {
    int n;
    char job[16];
    char lines[4][64];
};

static void ml_cb(const char *job, const char *text, void *ctx) {
    struct mlctx *mc = ctx;

    if (mc->n < 4) {
        (void)snprintf(mc->job, sizeof mc->job, "%s", job);
        (void)snprintf(mc->lines[mc->n], sizeof mc->lines[mc->n], "%s", text);
    }
    mc->n++;
}

struct tsctx {
    int n;
    char ts[12];
    char job[16];
    char line[64];
};

static void ts_cb(const char *ts, const char *job, const char *text,
                  void *ctx) {
    struct tsctx *tc = ctx;

    (void)snprintf(tc->ts, sizeof tc->ts, "%s", ts);
    (void)snprintf(tc->job, sizeof tc->job, "%s", job);
    (void)snprintf(tc->line, sizeof tc->line, "%s", text);
    tc->n++;
}

int main(void) {
    static unsigned char mdb[512];
    char job[16];
    char text[MDB_TEXT_MAX];

    /* Job and line, in the order the service writes them; spaces kept,
     * trailing spaces trimmed. */
    (void)memset(mdb, 0, sizeof mdb);
    put_general(mdb + 12, "JOB1");
    put_text(mdb + 12 + 56, "IEF403I JOB1 - STARTED   ");
    assert(mdb_line((const char *)mdb, 12 + 56 + 10 + 25, job, sizeof job, text,
                    sizeof text));
    assert(strcmp(job, "JOB1") == 0);
    assert(strcmp(text, "IEF403I JOB1 - STARTED") == 0);

    /* A line of one word keeps the word. */
    (void)memset(mdb, 0, sizeof mdb);
    put_general(mdb + 12, "J2");
    put_text(mdb + 12 + 56, "STARTED");
    assert(mdb_line((const char *)mdb, 12 + 56 + 10 + 7, job, sizeof job, text,
                    sizeof text));
    assert(strcmp(job, "J2") == 0 && strcmp(text, "STARTED") == 0);

    /* No text object: nothing to show, and the job is still known. */
    (void)memset(mdb, 0, sizeof mdb);
    put_general(mdb + 12, "J3");
    assert(!mdb_line((const char *)mdb, 12 + 56, job, sizeof job, text,
                     sizeof text));
    assert(strcmp(job, "J3") == 0 && text[0] == '\0');

    /* A length that runs past the copy stops the walk: the block comes
     * from another address space, so its lengths are input. */
    (void)memset(mdb, 0, sizeof mdb);
    put_text(mdb + 12, "SHOULD NOT APPEAR");
    mdb[12] = 0x7F; /* claims 32k */
    mdb[13] = 0xFF;
    assert(!mdb_line((const char *)mdb, 12 + 9 + 16, job, sizeof job, text,
                     sizeof text));

    /* Empty and short blocks are refused, not walked. */
    assert(!mdb_line(nullptr, 8, job, sizeof job, text, sizeof text));
    assert(!mdb_line((const char *)mdb, 8, job, sizeof job, text, sizeof text));
    assert(!mdb_line((const char *)mdb, 0, job, sizeof job, text, sizeof text));

    /* A zero-length object ends the walk without reading further. */
    (void)memset(mdb, 0, sizeof mdb);
    mdb[12] = 0;
    mdb[13] = 0;
    mdb[14] = 0;
    mdb[15] = 4;
    assert(
        !mdb_line((const char *)mdb, 32, job, sizeof job, text, sizeof text));

    /* Multi-line WTO: two text objects in one MDB both get emitted. */
    {
        struct mlctx mc = {0, "", {"", "", "", ""}};
        int off = 12;

        (void)memset(mdb, 0, sizeof mdb);
        put_general(mdb + off, "CONSOLE");
        off += 56;
        put_text(mdb + off, "IEE115I 15.41.30 2026.337 ACTIVITY");
        off += 10 + 34;
        put_text(mdb + off, "JOBS  M/S  TS USERS");
        off += 10 + 19;
        assert(mdb_walk((const char *)mdb, off, ml_cb, &mc) == 2);
        assert(mc.n == 2);
        assert(strcmp(mc.job, "CONSOLE") == 0);
        assert(strcmp(mc.lines[0], "IEE115I 15.41.30 2026.337 ACTIVITY") == 0);
        assert(strcmp(mc.lines[1], "JOBS  M/S  TS USERS") == 0);
    }

    /* Timestamp extraction from MDBG +8 (MDBGTIMH). */
    {
        struct tsctx tc = {0, "", "", ""};
        int off = 12;

        (void)memset(mdb, 0, sizeof mdb);
        put_general(mdb + off, "JES2");
        (void)memcpy(mdb + off + 8, "23.14.05", 8);
        off += 56;
        put_text(mdb + off, "$HASP373 JOB1 STARTED");
        off += 10 + 21;
        assert(mdb_walk_ts((const char *)mdb, off, ts_cb, &tc) == 1);
        assert(tc.n == 1);
        assert(strcmp(tc.ts, "23.14.05") == 0);
        assert(strcmp(tc.job, "JES2") == 0);
        assert(strcmp(tc.line, "$HASP373 JOB1 STARTED") == 0);
    }

    (void)printf("test_mdb: ok\n");
    return 0;
}
