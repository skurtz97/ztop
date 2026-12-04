/** @file mdb.c
 *  @brief The MDB object walk.  See src/mdb.h.
 */
#include "mdb.h"

#include <string.h>

/** Copy @p n bytes, stop at the first blank or NUL, terminate. */
static void trim_copy(char *dst, size_t len, const char *src, int n) {
    int i = 0;

    if (len == 0)
        return;
    while (i < n && src[i] != '\0' && src[i] != ' ')
        i++;
    if ((size_t)i >= len)
        i = (int)len - 1;
    (void)memcpy(dst, src, (size_t)i);
    dst[i] = '\0';
}

/** Copy @p n bytes of message text, keeping spaces and trimming trailing
 *  blanks and NULs. */
static void rtrim_copy(char *dst, size_t len, const char *src, int n) {
    int end = n;

    if (len == 0)
        return;
    while (end > 0 && (src[end - 1] == ' ' || src[end - 1] == '\0'))
        end--;
    if ((size_t)end >= len)
        end = (int)len - 1;
    for (int i = 0; i < end; i++)
        dst[i] = src[i] == '\0' ? ' ' : src[i];
    dst[end] = '\0';
}

bool mdb_line(const char *mdb, int len, char *job, size_t joblen, char *text,
              size_t textlen) {
    const unsigned char *m = (const unsigned char *)mdb;
    int p;
    int found = 0;

    if (joblen > 0)
        job[0] = '\0';
    if (textlen > 0)
        text[0] = '\0';
    if (mdb == nullptr || len <= 0)
        return false;
    /* IEAVM105: 12-byte header (MDBHLEN=12), then typed objects:
     * type 1 (MDBG) has MDBGJBNM at +48 (8 bytes);
     * type 4 (MDBT) has MDBTMSGT at +10 (MDBTMBOB=10). */
    for (p = 12; p + 4 <= len;) {
        int olen = (m[p] << 8) | m[p + 1];
        int otype = (m[p + 2] << 8) | m[p + 3];

        if (olen < 4 || p + olen > len)
            break; /* a length that does not fit is not a length */
        if (otype == 1 && olen >= 56) {
            trim_copy(job, joblen, (const char *)m + p + 48, 8);
        } else if (otype == 4 && olen > 10 && found == 0) {
            rtrim_copy(text, textlen, (const char *)m + p + 10, olen - 10);
            found = 1;
        }
        p += olen;
    }
    return found != 0;
}

int mdb_walk_ts(const char *mdb, int len, mdb_line_ts_fn fn, void *ctx) {
    const unsigned char *m = (const unsigned char *)mdb;
    char ts[12] = "";
    char job[16] = "";
    char text[MDB_TEXT_MAX];
    int p;
    int count = 0;

    if (mdb == nullptr || len <= 0 || fn == nullptr)
        return 0;
    for (p = 12; p + 4 <= len;) {
        int olen = (m[p] << 8) | m[p + 1];
        int otype = (m[p + 2] << 8) | m[p + 3];

        if (olen < 4 || p + olen > len)
            break;
        if (otype == 1) {
            if (olen >= 16)
                trim_copy(ts, sizeof ts, (const char *)m + p + 8, 8);
            if (olen >= 56)
                trim_copy(job, sizeof job, (const char *)m + p + 48, 8);
        } else if (otype == 4 && olen > 10) {
            rtrim_copy(text, sizeof text, (const char *)m + p + 10, olen - 10);
            fn(ts, job, text, ctx);
            count++;
        }
        p += olen;
    }
    return count;
}

struct walk_shim {
    mdb_line_fn fn;
    void *ctx;
};

static void walk_shim_cb(const char *ts, const char *job, const char *text,
                         void *ctx) {
    struct walk_shim *s = ctx;

    (void)ts;
    s->fn(job, text, s->ctx);
}

int mdb_walk(const char *mdb, int len, mdb_line_fn fn, void *ctx) {
    struct walk_shim s = {fn, ctx};

    if (fn == nullptr)
        return 0;
    return mdb_walk_ts(mdb, len, walk_shim_cb, &s);
}
