/**
 * @file ztop.c
 * @brief What z/OS has where: storage by subpool, the system, and jobs.
 *
 * One-shot reports for scripts and a full-screen view for people.  The
 * view is built on libtui, which knows nothing about z/OS: ztop supplies
 * the model, the messages and the tables.
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "jes.h"
#include "mdb.h"
#include "sys.h"
#include "tui.h"
#include "uss.h"
#include "vsm.h"
#include "zmcs.h"

static const char ZTOP_VERSION[] = "0.4";

/* The console is on by default in interactive mode: src/zmcs.s checks
 * TESTAUTH FCTN=1 before MODESET, so an unauthorized run returns rc 12
 * cleanly instead of abending S047. */
static bool console_opt = true;

/* The stub in src/zmcs.s addresses these fields by offset, and those are
 * the -m32 offsets: a pointer is 4 bytes there, so the same struct on a
 * 64-bit host has a different shape and the check would only be noise.
 * The guard exists for the Linux sanitizer build, not as a portability
 * claim. */
#ifdef __MVS__
static_assert(offsetof(zmcs_req, save) == 40, "zmcs_req.save");
static_assert(offsetof(zmcs_req, ret) == 184, "zmcs_req.ret");
static_assert(offsetof(zmcs_req, regs) == 192, "zmcs_req.regs");
static_assert(offsetof(zmcs_req, csa) == 288, "zmcs_req.csa");
static_assert(offsetof(zmcs_req, plist) == 296, "zmcs_req.plist");
static_assert(offsetof(zmcs_req, alet) == 32, "zmcs_req.alet");
static_assert(offsetof(zmcs_req, ecb) == 28, "zmcs_req.ecb");
static_assert(offsetof(zmcs_req, rsn) == 24, "zmcs_req.rsn");
#endif

#ifdef __MVS__
/* HLASM upcases the ESD name of the CSECT, so the assembler side is
 * exported as ZVSLIST whatever case the source is written in. */
extern int zvslist(void *) __asm__("ZVSLIST");
#pragma linkage(zvslist, OS)


/* The 31-bit request block.  VSMLIST cannot be issued in AMODE 64 (MVS
 * Authorized Assembler Services Reference, table 3), so the stub runs in
 * AMODE 31 and addresses this block with L-type instructions: it, its
 * save area and the work area have to be below 2 GB, which in a 64-bit
 * program means __malloc31 and nothing else.  R13 is saved by the stub,
 * so the save area lives in that block too, not in the read-only CSECT.
 *
 * The save area is first, so that R13 is the block itself: the service
 * puts R2-R12 back with 32-bit loads, which leaves their high halves as
 * the service's own leftovers, and the block address it was handed in one
 * of those registers cannot be used again afterwards.  R13 it must keep.
 *
 * The address fields are 4-byte unsigned, not pointers: a 31-bit address
 * is what the stub can use, and the layout then holds in both builds. */
typedef struct zreq {
    alignas(8) unsigned long long save[18]; /* 0: the macro's save area */
    int area;                               /* 144 */
    unsigned len;                           /* 148 */
    unsigned wk;                            /* 152: 31-bit work area */
    int rc;                                 /* 156 */
    int space;                              /* 160 */
    alignas(8) unsigned long long ret;      /* 168: the caller's R14 */
    alignas(8) unsigned long long regs[12]; /* 176: the caller's R2..R13 */
} zreq;
static_assert(alignof(zreq) == 8, "zreq: the stub needs doublewords");
static_assert(offsetof(zreq, save) == 0, "zreq.save");
static_assert(offsetof(zreq, area) == 144, "zreq.area");
static_assert(offsetof(zreq, wk) == 152, "zreq.wk");
static_assert(offsetof(zreq, space) == 160, "zreq.space");
static_assert(offsetof(zreq, ret) == 168, "zreq.ret");
static_assert(offsetof(zreq, regs) == 176, "zreq.regs");
/* 2 through 13 are what the OS linkage convention hands back to the
 * caller, and the standard save area is 4-byte slots: a 64-bit callee
 * cannot keep its non-volatile registers in it, so the stub keeps them
 * here, 8 bytes each. */
static_assert(offsetof(zreq, regs) + 12 * 8 == sizeof(zreq), "zreq.regs");

static constexpr unsigned WORK_SIZE = 1024 * 1024;

/* One block below the bar for the request and its work area, allocated
 * on the first storage read and never freed: the heap count in
 * tests/leakcheck.sh stays flat because this happens once, before any
 * refresh.  Nothing else in ztop needs 31-bit storage. */
struct zarena {
    zreq req;
    alignas(8) unsigned char work[WORK_SIZE];
    alignas(8) zmcs_req creq;
    char creq_name[8];
    unsigned creq_consid;
    alignas(8) char mdb[ZMCS_MDB_MAX];
    int mdb_len;
    alignas(8) unsigned char cmd_buf[2 + 128];
    alignas(8) jes_work jesw;
};

static struct zarena *arena_get(void) {
    static struct zarena *p;

    if (p == nullptr) {
        void *q = __malloc31(sizeof *p);

        /* A 31-bit address that came back above 2 GB is not one the stub
         * can use, and casting it would be the very bug this is for. */
        if (q != nullptr && ((uintptr_t)q >> 31) == 0) {
            p = q;
            memset(p, 0, sizeof *p);
        }
    }
    return p;
}
#endif

static const char *const area_name[] = {"csa", "sqa", "lsqa", "pvt"};
static const char *const area_upper[] = {"CSA", "SQA", "LSQA", "PVT"};

/** @brief A byte count in K, M or G, whichever fits best. */
static void human(uint64_t n, char *buf, size_t len) {
    if (n >= (1ULL << 30))
        (void)snprintf(buf, len, "%.1fG", (double)n / (double)(1ULL << 30));
    else if (n >= (1ULL << 20))
        (void)snprintf(buf, len, "%.1fM", (double)n / (double)(1ULL << 20));
    else if (n >= (1ULL << 10))
        (void)snprintf(buf, len, "%.1fK", (double)n / (double)(1ULL << 10));
    else
        (void)snprintf(buf, len, "%llu", (unsigned long long)n);
}

#ifdef __MVS__
static void hexdump(const char *tag, const unsigned char *p, unsigned int len,
                    unsigned int max) {
    unsigned int i, j;

    if (len > max)
        len = max;
    for (i = 0; i < len; i += 16) {
        (void)fprintf(stderr, "%s %04X:", tag, i);
        for (j = 0; j < 16 && i + j < len; j++)
            (void)fprintf(stderr, " %02X", p[i + j]);
        (void)fputc('\n', stderr);
    }
}

static void dump_work(const vsm_info *v, const unsigned char *workp,
                      const unsigned char *data, unsigned int len, int rc) {
    (void)fprintf(stderr, "ztop: VSMLIST %s %s rc=%d data=%08X len=%u\n",
                  area_name[v->area - 1],
                  v->space == VSM_UNALLOC ? "UNALLOC" : "FREE", rc,
                  (unsigned int)(uintptr_t)data, len);
    hexdump("work", workp, 32, 32);
    if (data != nullptr && len > 0)
        hexdump("data", data, len, 256);
}

static bool fetch_one(vsm_info *v, int area, int space, bool dump) {
    int calls = 0;
    const unsigned char *data;
    unsigned int len;
    struct zarena *z = arena_get();
    zreq *req;

    if (z == nullptr) {
        (void)snprintf(v->err, sizeof v->err,
                       "no storage below 2 GB for the VSMLIST work area");
        return false;
    }
    req = &z->req;
    vsm_reset(v, (unsigned int)area, (unsigned int)space);
    memset(z->work, 0, 4); /* the return code must start at 0 */
    for (;;) {
        bool ok;

        *req = (zreq){};

        if (++calls > 64) {
            (void)snprintf(v->err, sizeof v->err,
                           "VSMLIST did not finish after 64 calls");
            return false;
        }
        req->area = area;
        req->space = space;
        req->len = WORK_SIZE;
        req->wk = (unsigned)(uintptr_t)z->work;
        req->rc = -1;
        if (dump)
            (void)printf("arena %p work %p len %u\n", (void *)z,
                         (void *)z->work, (unsigned int)sizeof *z);
        (void)zvslist(req);
        if (req->rc != 0 && req->rc != 4) {
            (void)snprintf(v->err, sizeof v->err, "VSMLIST returned %d",
                           req->rc);
            return false;
        }
        if (!vsm_work_data(z->work, WORK_SIZE, &data, &len)) {
            (void)snprintf(v->err, sizeof v->err,
                           "VSMLIST work area has an unusable data pointer");
            return false;
        }
        if (dump && data != nullptr)
            dump_work(v, z->work, data, len, req->rc);
        ok = space == VSM_UNALLOC ? vsm_parse_unalloc(v, data, len)
                                  : vsm_parse_alloc(v, data, len);
        if (!ok)
            return false;
        if (req->rc == 0)
            return true;
        /* rc 4: the service wants the same request and work area again. */
    }
}
#else
static bool fetch_one(vsm_info *v, int area, int space, bool dump) {
    (void)area;
    (void)space;
    (void)dump;
    (void)snprintf(v->err, sizeof v->err, "VSMLIST is only available on z/OS");
    return false;
}
#endif

static bool collect_area(vsm_info *v, int area, bool dump) {
    if (!fetch_one(v, area, VSM_FREE, dump))
        return false;
    if (area == VSM_CSA || area == VSM_PVT) {
        vsm_info u;

        if (fetch_one(&u, area, VSM_UNALLOC, dump)) {
            v->unalloc = u.unalloc;
            v->unalloc_blocks = u.unalloc_blocks;
            v->largest_unalloc = u.largest_unalloc;
            v->nregion = u.nregion;
            memcpy(v->region, u.region, sizeof v->region);
            v->unalloc_valid = true;
        } else {
            (void)snprintf(v->err, sizeof v->err, "%s", u.err);
        }
    }
    return true;
}

/** @brief Fraction of the mapped area in use, or -1 when there is no total. */
/* Only CSA and PVT get an unallocated pass, so only they have a total. */
static bool has_total(const vsm_info *v) {
    return (v->area == VSM_CSA || v->area == VSM_PVT) && v->unalloc_valid;
}

static int pct(const vsm_info *v) {
    uint64_t total;

    if (!has_total(v))
        return -1;
    total = v->foot + v->unalloc;
    if (total == 0)
        return 0;
    return (int)((v->used * 100u + total / 2) / total);
}

static void print_area(const vsm_info *v) {
    const char *name = area_name[v->area - 1];
    bool pvt = v->area == VSM_PVT;
    int p = pct(v);
    int i;

    (void)printf("area %s: used %llu (below 16M %llu above 16M %llu) free %llu "
                 "mapped %llu blocks %u",
                 name, (unsigned long long)v->used,
                 (unsigned long long)v->below, (unsigned long long)v->above,
                 (unsigned long long)v->free, (unsigned long long)v->foot,
                 v->blocks);
    if (v->area == VSM_CSA && v->unalloc_valid)
        (void)printf(" unallocated %llu total %llu use %d%%",
                     (unsigned long long)v->unalloc,
                     (unsigned long long)(v->foot + v->unalloc), p);
    if (pvt)
        (void)printf(" tcbs %u", v->tcbs);
    (void)printf("\n");

    if (pvt)
        (void)printf("%3s %3s %8s %5s %10s %10s %10s %10s %8s\n", "sp", "key",
                     "tcb", "blks", "used", "free", "mapped", "largest",
                     "addr");
    else
        (void)printf("%3s %3s %6s %10s %10s %10s %10s %17s\n", "sp", "key",
                     "blks", "used", "free", "mapped", "largest", "address");

    for (i = 0; i < v->nsub; i++) {
        const vsm_subpool *s = &v->sub[i];
        char addr[32];

        if (s->blocks == 0)
            (void)snprintf(addr, sizeof addr, "-");
        else if (pvt)
            (void)snprintf(addr, sizeof addr, "%08X", (unsigned int)s->lo);
        else
            (void)snprintf(addr, sizeof addr, "%08X-%08X", (unsigned int)s->lo,
                           (unsigned int)s->hi);
        if (pvt)
            (void)printf("%3u %3u %08X %5u %10llu %10llu %10llu %10llu %s\n",
                         s->id, s->key, (unsigned int)s->tcb, s->blocks,
                         (unsigned long long)s->used,
                         (unsigned long long)s->free,
                         (unsigned long long)s->foot,
                         (unsigned long long)s->largest, addr);
        else
            (void)printf("%3u %3u %6u %10llu %10llu %10llu %10llu %s\n", s->id,
                         s->key, s->blocks, (unsigned long long)s->used,
                         (unsigned long long)s->free,
                         (unsigned long long)s->foot,
                         (unsigned long long)s->largest, addr);
    }
    if (v->truncated)
        (void)printf("(subpool list truncated at %d rows)\n", VSM_MAX_SUB);

    if (v->unalloc_valid) {
        (void)printf("unallocated %llu bytes in %u blocks, largest %llu",
                     (unsigned long long)v->unalloc, v->unalloc_blocks,
                     (unsigned long long)v->largest_unalloc);
        for (i = 0; i < v->nregion && i < VSM_MAX_REGION; i++)
            (void)printf("%s %08X+%08X", i == 0 ? " regions" : ",",
                         (unsigned int)v->region[i].addr,
                         (unsigned int)v->region[i].len);
        (void)printf("\n");
    }
    if (v->err[0] != '\0')
        (void)printf("warning: %s\n", v->err);
}

static void print_system(const zsys *z) {
    (void)printf(
        "system %s  host %s  os %s  machine %s  address spaces %d/%u\n",
        z->sysname, z->host, z->os, z->machine, z->njobs, z->slots);
    if (z->ipl_ok)
        (void)printf("ipl %04u-%02u-%02u %02u:%02u:%02u  real storage %llu K\n",
                     z->ipl.year, z->ipl.month, z->ipl.day, z->ipl.hour,
                     z->ipl.minute, z->ipl.second,
                     (unsigned long long)z->real_k);
}

static void print_page(const zpage *p) {
    (void)printf("aux storage  common %s%s  plpa %s%s  local %s  vio %s"
                 ", journal %u\n",
                 p->common_pds ? "yes" : "no", p->common_full ? " full" : "",
                 p->plpa_pds ? "yes" : "no", p->plpa_full ? " full" : "",
                 p->local_paging ? "on" : "off",
                 p->vio_journaling ? "on" : "off", p->vio_ci);
}

static void print_jobs(const zsys *z) {
    int i;

    (void)printf("%4s %-8s %8s\n", "asid", "job", "ascb");
    for (i = 0; i < z->njobs; i++)
        (void)printf("%4u %-8s %08X\n", z->job[i].asid, z->job[i].name,
                     (unsigned int)z->job[i].ascb);
}

typedef struct pvt_row {
    uint32_t tcb;
    unsigned nsub;
    uint64_t used;
    uint64_t below;
    uint64_t above;
} pvt_row;

/* The console ring: 256 lines of 200 columns is 51K inside the model,
 * and it never grows. */
enum { LOG_LINES = 256, LOG_COLS = 200 };

/* The browser's sections, in the order the left pane lists them: the four
 * storage areas, then one section each for the rest.  SEC_* also indexes
 * the keymap masks. */
enum {
    SEC_CSA,
    SEC_SQA,
    SEC_LSQA,
    SEC_PVT,
    SEC_SYSTEM,
    SEC_JOBS,
    SEC_PAGING,
    SEC_PS,
    SEC_FS,
    SEC_LOG,
    SEC_SPOOL,
    SEC_SUBSYS,
    SEC_APF,
    SEC_LNKLST,
    SEC_SYM,
    SEC_USERS,
    SEC_TCB,
    SEC_STORAGE, /* the group row: the four areas as one openable folder */
    SEC_COUNT
};
static const char *const sec_names[SEC_COUNT] = {
    "CSA",          "SQA",        "LSQA",       "PVT",       "SYSTEM",
    "ADDR SPACES",  "PAGING",     "PROCESSES",  "FILE SYSTEMS", "CONSOLE",
    "JOBS",         "SUBSYSTEMS", "APF LIST",   "LINKLIST",  "SYMBOLS",
    "ONLINE USERS", "TCB TREE",   "STORAGE",
};
/* The collector and the storage code predate the browser and switch on
 * tab and sub; the browser keeps those two derived from the section. */
static const int sec_tab[SEC_COUNT] = {0, 0, 0, 0,  1,  2,  3,  4,  5,
                                       6, 7, 8, 9, 10, 11, 12, 13, 0};
static const int sec_sub[SEC_COUNT] = {0, 1, 2, 3, 0, 0, 0, 0, 0,
                                       0, 0, 0, 0, 0, 0, 0, 0, 0};

enum { MAX_ONLINE_USERS = 256 };

typedef struct online_user {
    char user[32];
    char type[8]; /* "TSO" or "USS" */
    char line[32];
    char host[64];
    unsigned int asid;
    uint32_t ascb;
    uint32_t tsb;
    int pid;
    long login_sec;
} online_user;

typedef struct app {
    vsm_info info[4];
    bool have[4];
    char err[4][160];
    zsys sys;
    bool have_sys;
    char sys_err[160];
    zpage page;
    bool have_page;
    char page_err[160];
    int interval;
    int collect_ms;
    bool paused;
    bool help;
    int sec;       /* the left pane's selection */
    int pane;      /* 0 sections, 1 objects */
    bool sto_open; /* the STORAGE group is expanded */
    int tab;       /* derived from sec, for the collector and the old views */
    int sub;
    tui_table storage;
    tui_table jobs;
    tui_app *tapp;
    char host[65];
    int sub_sort, sub_dir;
    int job_sort, job_dir;
    int sub_order[VSM_MAX_SUB];
    int job_order[ZJOB_MAX];
    bool popup;
    bool pvt_fold;
    bool tcb_popup;
    char filter[32];
    tui_input fin;
    tui_input cin;
    bool filtering;
    bool commanding;
    char note[96]; /* what the last command rejected, until the next key */
    int sub_rows;
    int job_rows;
    unsigned char trend[4][32]; /* per-area use%, newest last */
    int ntrend[4];
    tui_viewport pvt_vp;
    tui_viewport kv_vp;  /* SYSTEM and PAGING rows */
    tui_viewport sec_vp; /* the left menu's scroll, when it cannot fit */
    pvt_row pvt[VSM_MAX_SUB];
    int npvt;
    uss_ps_list ps;
    uss_fs_list fs;
    bool have_ps;
    bool have_fs;
    tui_table pst;
    tui_table fst;
    /* The console log: one ring of lines in the model; the AMODE 31
     * request block, console id, and MDB buffer live below 2 GB in
     * struct zarena (see arena_get). */
    char log[LOG_LINES][LOG_COLS];
    int nlog;
    int log_next;
    bool log_on;
    char log_err[160];
    char log_name[9];
    unsigned int log_consid;
    int log_act_rc;
    int log_act_rsn;
    int log_poll_rc;
    int log_poll_rsn;
    int log_cmd_rc;
    int log_cmd_rsn;
    int log_mdbs;
    int log_parsed;
    int log_last_len;
    unsigned char log_mdb_head[16];
    tui_viewport log_vp;
    /* Row line-command modal, detail modal, double-click, and confirmation. */
    bool linecmd;
    int lcmd_sel;
    bool detail_modal;
    int64_t last_click_ms;
    int last_click_sec;
    int last_click_lvl;
    int last_click_row;
    bool confirming;
    int confirm_kind;
    int confirm_pid;
    int confirm_sig;
    char confirm_target[32];
    char confirm_msg[96];
    /* JES2 jobs & spool browser: 0 = jobs, 1 = job DDs, 2 = spool lines. */
    jes_job_list jjobs;
    bool have_jjobs;
    int sj_order[JES_MAX_JOBS];
    int sj_rows;
    jes_dd_list jdds;
    bool have_jdds;
    char spool_job[24];
    jes_spool jspool;
    bool have_jspool;
    char spool_dd[64];
    int spool_lvl;
    int spool_modal; /* 0 = closed, 1 = DD list modal, 2 = spool file modal */
    int spool_col;   /* horizontal pan in spool file modal */
    tui_table sj_tbl;
    tui_table sdd_tbl;
    tui_viewport sp_vp;
    /* MVS subsystems from CVT -> JESCT -> SSCT chain. */
    zsubsys_list subsys;
    bool have_subsys;
    int ss_order[ZSUBSYS_MAX];
    int ss_rows;
    tui_table ss_tbl;
    /* APF list (CSVAPF REQUEST=LIST), LNKLST (LLT), and System Symbols. */
    zapf_list apf;
    bool have_apf;
    char apf_err[96];
    int apf_order[ZAPF_MAX];
    int apf_rows;
    tui_table apf_tbl;
    zlnklst lnklst;
    bool have_lnklst;
    int lnk_order[ZLNKLST_MAX];
    int lnk_rows;
    tui_table lnk_tbl;
    zsym_list syms;
    bool have_syms;
    int sym_order[ZSYM_MAX];
    int sym_rows;
    tui_table sym_tbl;
    /* Online users: TSO/E (ASCBTSB != 0) + USS/SSH (utmpx). */
    uss_user_list uusers;
    online_user users[MAX_ONLINE_USERS];
    int nusers;
    int user_order[MAX_ONLINE_USERS];
    int user_rows;
    bool have_users;
    tui_table user_tbl;
    /* TCB tree (ASCB -> ASXB -> TCBLTC/TCBNTC) and PS process tree. */
    ztcb_list tcbs;
    bool have_tcbs;
    tui_tree tcb_tree;
    bool ps_tree_mode;
    tui_tree ps_tree;
} app;

enum {
    CFM_NONE = 0,
    CFM_KILL,
    CFM_CANCEL_AS,
    CFM_CANCEL_USER,
    CFM_JOB_HOLD,
    CFM_JOB_REL,
    CFM_JOB_CAN,
    CFM_JOB_PURGE,
};

enum { SS_SP, SS_KEY, SS_BLOCKS, SS_USED, SS_FREE, SS_LARGEST, SS_COUNT };
enum { JS_ASID, JS_JOB, JS_ADDR, JS_COUNT };

/* One row of the SYSTEM or PAGING middle pane.  The value is formatted
 * here, not in the draw, because the detail pane reads the same row. */
typedef struct kvrow {
    char label[16];
    char value[48];
    tui_style st;
} kvrow;

static const char *const sub_sort_names[SS_COUNT] = {
    "sp", "key", "blocks", "used", "free", "largest",
};
static const char *const job_sort_names[JS_COUNT] = {"asid", "job", "ascb"};

/* qsort has no context argument; these are set right before each call and
 * the application is single-threaded. */
static const vsm_info *sort_info;
static const zsys *sort_sys;
static int sort_key, sort_dir;

static int cmp_u64(uint64_t a, uint64_t b) {
    return (a > b) - (a < b);
}
/* ---- the folded PVT view: one row per TCB ---- */

/* Defined with the filter, needed by the folded table and by collect. */
static bool match(const char *hay, const char *pat);
static void order_storage(app *a);

/* Defined below; the tick and the command bar use them. */
static void log_start(app *a);
static void log_poll(app *a);
static void log_stop(app *a);
static void log_cmd(app *a, const char *text);
static void spool_refresh_jobs(app *a);
static void spool_open_dds(app *a);
static void spool_open_file(app *a);
static void filter_spool(app *a);
static void filter_subsys(app *a);
static void subsys_refresh(app *a);
static void filter_apf(app *a);
static void apf_refresh(app *a);
static void filter_lnklst(app *a);
static void lnklst_refresh(app *a);
static void filter_syms(app *a);
static void syms_refresh(app *a);
static void filter_users(app *a);
static void users_refresh(app *a);
static void tcb_refresh(app *a);
static void build_ps_tree(app *a);
static const uss_proc *ps_selected_proc(const app *a);
static bool panel_has_linecmds(const app *a);
static void open_linecmd_modal(app *a);
static void panel_default_action(app *a, int w, int h);

/* The console is named after the caller, so two people (or two sessions)
 * do not collide on one name and the RACF profile can be that user's
 * alone.  The service checks MVS.MCSOPER.<name>, so the name is not a
 * secret: an unauthorised user choosing someone else's name is refused. */
static void console_name(char *name) {
    const char *from = getenv("LOGNAME");

    if (from == nullptr || *from == '\0')
        from = getenv("USER");
    (void)memset(name, ' ', 8);
    if (from == nullptr)
        from = "ZTOP";
    for (int i = 0; i < 8 && from[i] != '\0'; i++) {
        unsigned char c = (unsigned char)from[i];

        if (c >= 'a' && c <= 'z')
            c = (unsigned char)(c - 'a' + 'A');
        name[i] =
            (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ? (char)c : '_';
    }
}

static int tcb_order[VSM_MAX_SUB];

static int cmp_tcb(const void *pa, const void *pb) {
    const vsm_subpool *a = &sort_info->sub[*(const int *)pa];
    const vsm_subpool *b = &sort_info->sub[*(const int *)pb];

    return (a->tcb > b->tcb) - (a->tcb < b->tcb);
}

/* Group the subpools by owning TCB.  Sorted first, so the grouping is a
 * linear pass and the row table needs no allocation. */
static void build_pvt(app *a) {
    const vsm_info *v = &a->info[3];

    a->npvt = 0;
    if (!a->have[3])
        return;
    for (int i = 0; i < v->nsub; i++)
        tcb_order[i] = i;
    sort_info = v;
    qsort(tcb_order, (size_t)v->nsub, sizeof tcb_order[0], cmp_tcb);
    for (int i = 0; i < v->nsub; i++) {
        const vsm_subpool *s = &v->sub[tcb_order[i]];
        pvt_row *r;

        if (a->npvt > 0 && a->pvt[a->npvt - 1].tcb == s->tcb) {
            r = &a->pvt[a->npvt - 1];
        } else {
            if (a->npvt >= VSM_MAX_SUB)
                break;
            r = &a->pvt[a->npvt++];
            *r = (pvt_row){s->tcb, 0, 0, 0, 0};
        }
        r->nsub++;
        r->used += s->used;
        r->below += s->below;
        r->above += s->above;
    }
    {
        int n = 0;

        for (int i = 0; i < a->npvt; i++) {
            char key[16];

            (void)snprintf(key, sizeof key, "%08X",
                           (unsigned int)a->pvt[i].tcb);
            if (match(key, a->filter))
                a->pvt[n++] = a->pvt[i];
        }
        a->npvt = n;
    }
}

/* The viewport and row count the keys act on, whichever section is open,
 * so a folded PVT and the JOBS table never need their own copy of the
 * movement code. */
static bool folded(const app *a) {
    return a->sec == SEC_PVT && a->pvt_fold;
}

static tui_viewport *vp_of(app *a) {
    if (a->sec <= SEC_PVT)
        return folded(a) ? &a->pvt_vp : &a->storage.vp;
    if (a->sec == SEC_JOBS)
        return &a->jobs.vp;
    if (a->sec == SEC_PS)
        return a->ps_tree_mode ? &a->ps_tree.vp : &a->pst.vp;
    if (a->sec == SEC_FS)
        return &a->fst.vp;
    if (a->sec == SEC_LOG)
        return &a->log_vp;
    if (a->sec == SEC_SPOOL) {
        if (a->spool_lvl == 1)
            return &a->sdd_tbl.vp;
        if (a->spool_lvl == 2)
            return &a->sp_vp;
        return &a->sj_tbl.vp;
    }
    if (a->sec == SEC_SUBSYS)
        return &a->ss_tbl.vp;
    if (a->sec == SEC_APF)
        return &a->apf_tbl.vp;
    if (a->sec == SEC_LNKLST)
        return &a->lnk_tbl.vp;
    if (a->sec == SEC_SYM)
        return &a->sym_tbl.vp;
    if (a->sec == SEC_USERS)
        return &a->user_tbl.vp;
    if (a->sec == SEC_TCB)
        return &a->tcb_tree.vp;
    return &a->kv_vp;
}

static int build_rows(const app *a, kvrow *rows, int max);

static int vrows(const app *a) {
    kvrow tmp[16];

    if (a->sec <= SEC_PVT)
        return folded(a) ? a->npvt : a->sub_rows;
    if (a->sec == SEC_JOBS)
        return a->job_rows;
    if (a->sec == SEC_PS)
        return a->ps_tree_mode ? a->ps_tree.nvis : a->ps.nproc;
    if (a->sec == SEC_FS)
        return a->fs.nfs;
    if (a->sec == SEC_LOG)
        return a->nlog;
    if (a->sec == SEC_SPOOL) {
        if (a->spool_lvl == 1)
            return a->jdds.ndd;
        if (a->spool_lvl == 2)
            return a->jspool.nline;
        return a->sj_rows;
    }
    if (a->sec == SEC_SUBSYS)
        return a->ss_rows;
    if (a->sec == SEC_APF)
        return a->apf_rows;
    if (a->sec == SEC_LNKLST)
        return a->lnk_rows;
    if (a->sec == SEC_SYM)
        return a->sym_rows;
    if (a->sec == SEC_USERS)
        return a->user_rows;
    if (a->sec == SEC_TCB)
        return a->tcb_tree.nvis;
    if (a->sec == SEC_STORAGE)
        return 4;
    return build_rows(a, tmp, 16);
}

/* The middle pane's body: the box border takes the outermost cells. */
static tui_rect pane_body(tui_rect r) {
    return (tui_rect){r.x + 1, r.y + 1, r.w - 2, r.h - 2};
}

/* The pane geometry, shared by the draw and the hit test so a click lands
 * on what it looks like.  The detail column exists only when there is
 * width to spare; below 100 columns Enter opens the popup instead. */
typedef struct panes {
    tui_rect left, mid, right;
    bool side;
} panes;

static panes panes_of(int w, int h) {
    panes p;
    /* header, key legend and the command line that is always on screen */
    tui_rect full = {0, 1, w, h - 3};

    p.left = (tui_rect){0, 0, 0, 0};
    p.right = p.left;
    p.mid = full;
    p.side = w >= 100;
    if (w >= 60 && h >= 16) {
        tui_split_h(full, w >= 84 ? 18 : 16, &p.left, &p.mid);
        if (p.side) {
            int rw = w / 3;

            if (rw < 36)
                rw = 36;
            if (rw > 60)
                rw = 60;
            tui_split_h(p.mid, p.mid.w - rw, &p.mid, &p.right);
        }
    }
    return p;
}

static int cmp_u32(uint32_t a, uint32_t b) {
    return (a > b) - (a < b);
}

static int cmp_sub(const void *pa, const void *pb) {
    int ia = *(const int *)pa;
    int ib = *(const int *)pb;
    const vsm_subpool *a = &sort_info->sub[ia];
    const vsm_subpool *b = &sort_info->sub[ib];
    int r = 0;

    switch (sort_key) {
    case SS_SP:
        r = cmp_u32(a->id, b->id);
        break;
    case SS_KEY:
        r = cmp_u32(a->key, b->key);
        break;
    case SS_BLOCKS:
        r = cmp_u32(a->blocks, b->blocks);
        break;
    case SS_USED:
        r = cmp_u64(a->used, b->used);
        break;
    case SS_FREE:
        r = cmp_u64(a->free, b->free);
        break;
    default:
        r = cmp_u64(a->largest, b->largest);
        break;
    }
    return r != 0 ? sort_dir * r : ia - ib;
}

static int cmp_job(const void *pa, const void *pb) {
    int ia = *(const int *)pa;
    int ib = *(const int *)pb;
    const zjob *a = &sort_sys->job[ia];
    const zjob *b = &sort_sys->job[ib];
    int r = 0;

    switch (sort_key) {
    case JS_ASID:
        r = cmp_u32(a->asid, b->asid);
        break;
    case JS_JOB:
        r = strcmp(a->name, b->name);
        break;
    default:
        r = cmp_u32(a->ascb, b->ascb);
        break;
    }
    return r != 0 ? sort_dir * r : ia - ib;
}

static const tui_col storage_cols[] = {
    {"SP", 3, true},       {"KY", 3, true},        {"BLKS", 8, true},
    {"USED", 10, true},    {"FREE", 10, true},     {"MAPPED", 10, true},
    {"LARGEST", 10, true}, {"ADDRESS", 17, false},
};

static const tui_col pvt_cols[] = {
    {"SP", 3, true},       {"KY", 3, true},    {"BLKS", 7, true},
    {"USED", 10, true},    {"FREE", 10, true}, {"MAPPED", 10, true},
    {"LARGEST", 10, true}, {"TCB", 9, false},
};

/* The folded PVT table: one row per TCB, with the 16M split and which side
 * of the line the TCB's storage is on. */
static const tui_col pvt_fold_cols[] = {
    {"TCB", 9, false},  {"SUBS", 5, true},  {"USED", 10, true},
    {"<16M", 10, true}, {">16M", 10, true}, {"LINE", 5, false},
};

static const tui_col job_cols[] = {
    {"ASID", 6, true},
    {"NAME", 9, false},
    {"KIND", 5, false},
    {"JOBID", 9, false},
    {"ASCB", 10, false},
};

/* Match an active address space name against JES2 SSI 80 jobs to distinguish
 * JES2 jobs (JOB/STC/TSU with a JOBID) from system address spaces (AS). */
static const jes_job *find_jes_job(const app *a, const char *name) {
    const jes_job *best = nullptr;

    if (!a->have_jjobs || name == nullptr || name[0] == '\0')
        return nullptr;
    for (int i = 0; i < a->jjobs.njob; i++) {
        const jes_job *j = &a->jjobs.job[i];

        if (strcmp(j->name, name) != 0)
            continue;
        if (best == nullptr || strncmp(j->phase, "EXEC", 4) == 0) {
            best = j;
            if (strncmp(j->phase, "EXEC", 4) == 0)
                break;
        }
    }
    return best;
}

static void pvt_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const pvt_row *r = &a->pvt[row];
    char u[16], b[16], ab[16];

    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%08X", (unsigned int)r->tcb);
        break;
    case 1:
        (void)snprintf(buf, len, "%u", r->nsub);
        break;
    case 2:
        human(r->used, u, sizeof u);
        (void)snprintf(buf, len, "%s", u);
        break;
    case 3:
        human(r->below, b, sizeof b);
        (void)snprintf(buf, len, "%s", b);
        break;
    case 4:
        human(r->above, ab, sizeof ab);
        (void)snprintf(buf, len, "%s", ab);
        break;
    default:
        (void)snprintf(buf, len, "%s",
                       r->below != 0 && r->above != 0 ? "BOTH"
                       : r->above != 0                ? ">16M"
                                                      : "<16M");
        break;
    }
}

static void storage_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    int i = row < a->sub_rows ? a->sub_order[row] : row;
    const vsm_subpool *s = &a->info[a->sub].sub[i];
    char u[16], f[16], m[16], l[16];

    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%u", s->id);
        break;
    case 1:
        (void)snprintf(buf, len, "%u", s->key);
        break;
    case 2:
        (void)snprintf(buf, len, "%u", s->blocks);
        break;
    case 3:
        human(s->used, u, sizeof u);
        (void)snprintf(buf, len, "%s", u);
        break;
    case 4:
        human(s->free, f, sizeof f);
        (void)snprintf(buf, len, "%s", f);
        break;
    case 5:
        human(s->foot, m, sizeof m);
        (void)snprintf(buf, len, "%s", m);
        break;
    case 6:
        human(s->largest, l, sizeof l);
        (void)snprintf(buf, len, "%s", l);
        break;
    default:
        if (a->sub == 3)
            (void)snprintf(buf, len, "%08X", (unsigned int)s->tcb);
        else if (s->blocks == 0)
            (void)snprintf(buf, len, "-");
        else
            (void)snprintf(buf, len, "%08X-%08X", (unsigned int)s->lo,
                           (unsigned int)s->hi);
        break;
    }
}

static void job_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    int i = row < a->job_rows ? a->job_order[row] : row;
    const zjob *j = &a->sys.job[i];
    const jes_job *jj;

    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%u", j->asid);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", j->name);
        break;
    case 2:
        jj = find_jes_job(a, j->name);
        (void)snprintf(buf, len, "%s",
                       jj != nullptr && jj->type[0] != '\0' ? jj->type : "AS");
        break;
    case 3:
        jj = find_jes_job(a, j->name);
        (void)snprintf(buf, len, "%s",
                       jj != nullptr && jj->jobid[0] != '\0' ? jj->jobid : "-");
        break;
    default:
        (void)snprintf(buf, len, "%08X", (unsigned int)j->ascb);
        break;
    }
}

static void sys_read(app *a) {
    zsys z;
    struct utsname u;

    (void)memcpy(&z, &a->sys, sizeof z);
    if (!zsys_read(&z)) {
        (void)snprintf(a->sys_err, sizeof a->sys_err,
                       "CVT/ASVT are only available on z/OS");
        a->have_sys = false;
        return;
    }
    if (uname(&u) == 0) {
        (void)snprintf(z.os, sizeof z.os, "%s %s", u.sysname, u.release);
        (void)snprintf(z.machine, sizeof z.machine, "%s", u.machine);
    }
    (void)snprintf(z.host, sizeof z.host, "%s", a->host);
    a->sys = z;
    a->have_sys = true;
    a->sys_err[0] = '\0';
}

/* Keep the last 32 samples of an area's use%, so the storage view can draw
 * its recent shape without keeping history anywhere else. */
static void push_trend(app *a, int i, int p) {
    unsigned char *t = a->trend[i];
    int *n = &a->ntrend[i];

    if (p < 0 || p > 100)
        return;
    if (*n == (int)sizeof a->trend[i]) {
        (void)memmove(t, t + 1, sizeof a->trend[i] - 1);
        (*n)--;
    }
    t[(*n)++] = (unsigned char)p;
}

static void collect(app *a) {
    struct timespec t0, t1;
    int i;

    (void)clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 0; i < 4; i++) {
        vsm_info v;

        if (collect_area(&v, i + 1, false)) {
            a->info[i] = v;
            a->have[i] = true;
            a->err[i][0] = '\0';
        } else {
            (void)snprintf(a->err[i], sizeof a->err[i], "%s", v.err);
        }
    }
    sys_read(a);
    a->have_page = zpage_read(&a->page);
    if (!a->have_page)
        (void)snprintf(a->page_err, sizeof a->page_err,
                       "ASMVT is only available on z/OS");
    build_pvt(a);
    order_storage(a);
    if (a->tab == 4) {
        a->have_ps = uss_ps_read(&a->ps);
        build_ps_tree(a);
    } else if (a->tab == 5)
        a->have_fs = uss_fs_read(&a->fs);
    log_poll(a);
    for (i = 0; i < 4; i++)
        if (a->have[i])
            push_trend(a, i, pct(&a->info[i]));
    (void)clock_gettime(CLOCK_MONOTONIC, &t1);
    a->collect_ms = (int)((t1.tv_sec - t0.tv_sec) * 1000 +
                          (t1.tv_nsec - t0.tv_nsec) / 1000000);
}

/* Section bit for the keymap's per-section mask. */
enum {
    MB_STORAGE = (1u << SEC_CSA) | (1u << SEC_SQA) | (1u << SEC_LSQA) |
        (1u << SEC_PVT),
    MB_SORTABLE = MB_STORAGE | (1u << SEC_JOBS),
    MB_FILTERABLE = MB_SORTABLE | (1u << SEC_SPOOL) | (1u << SEC_SUBSYS) |
                    (1u << SEC_APF) | (1u << SEC_LNKLST) | (1u << SEC_SYM) |
                    (1u << SEC_USERS),
    MB_FOLD = 1u << SEC_PVT,
    MB_PS = 1u << SEC_PS,
    MB_LOG = 1u << SEC_LOG,
    MB_SPOOL = 1u << SEC_SPOOL,
    MB_SUBSYS = 1u << SEC_SUBSYS,
    MB_ROWACT = (1u << SEC_PS) | (1u << SEC_FS) | (1u << SEC_JOBS) |
                (1u << SEC_SPOOL) | (1u << SEC_SUBSYS) | (1u << SEC_APF) |
                (1u << SEC_LNKLST) | (1u << SEC_SYM) | (1u << SEC_USERS) |
                (1u << SEC_TCB),
    MB_DISPLAY = (1u << SEC_FS) | (1u << SEC_JOBS) | (1u << SEC_SPOOL) |
                 (1u << SEC_SUBSYS) | (1u << SEC_APF) | (1u << SEC_LNKLST) |
                 (1u << SEC_SYM) | (1u << SEC_USERS),
    MB_SCROLL = ((1u << SEC_COUNT) - 1) & ~(1u << SEC_SYSTEM),
    MB_ALL = (1u << SEC_COUNT) - 1,
};

/* One table drives the footer hint and the help overlay, so a key that
 * moves cannot be documented in one place and forgotten in the other. */
static const tui_binding keymap[] = {
    /* panes */
    {"1-9", "section", "panes", MB_ALL, true},
    {"1a-1d", "storage area", "panes", MB_STORAGE | (1u << SEC_STORAGE), false},
    {"TAB", "switch pane", "panes", MB_ALL, true},
    {"[ ]", "prev/next sec", "panes", MB_ALL, false},
    {"Enter/s", "select / detail", "panes", MB_ROWACT, true},
    {"x", "line cmds", "panes", MB_ROWACT, true},
    {":", "command", "panes", MB_ALL, true},
    /* moving */
    {"j k", "up / down", "moving", MB_SCROLL, false},
    {"PgUp PgDn", "page", "moving", MB_SCROLL, false},
    {"g G", "top / bottom", "moving", MB_SCROLL, false},
    {"s S", "sort / rev", "moving", MB_STORAGE, true},
    {"o O", "sort / rev", "moving", 1u << SEC_JOBS, false},
    {"/", "filter", "moving", MB_FILTERABLE, true},
    {"t", "fold TCBs", "moving", MB_FOLD, false},
    /* SDSF-style row actions */
    {"?", "spool DDs", "actions", MB_SPOOL, false},
    {"h a", "hold / rel", "actions", MB_SPOOL, false},
    {"c p", "cancel / prg", "actions", MB_SPOOL, false},
    {"c", "cancel", "actions", (1u << SEC_JOBS) | (1u << SEC_USERS), false},
    {"i", "MVS display", "actions", MB_DISPLAY, false},
    {"K / X", "TERM / KILL", "actions", MB_PS, false},
    {"T", "tree view", "actions", MB_PS | MB_FOLD, false},
    {"Space/e/E", "toggle/expand", "actions", MB_PS | (1u << SEC_TCB), false},
    {"/", "MVS cmd", "actions", MB_LOG, true},
    /* the screen */
    {"P", "pause", "the screen", MB_ALL, false},
    {"r", "refresh", "the screen", MB_ALL, false},
    {"+ -", "1..60 s", "the screen", MB_ALL, false},
    {"H", "help", "the screen", MB_SPOOL, true},
    {"?", "help", "the screen", MB_ALL & ~MB_SPOOL, true},
    {"q", "quit", "the screen", MB_ALL, true},
};
enum { KEYMAP_COUNT = (int)(sizeof keymap / sizeof keymap[0]) };

static void draw_header(tui *t, const app *a) {
    char now[16];
    char ident[96];
    char seg[24];
    time_t clock_now = time(nullptr);
    struct tm tm;
    int x, maxw;

    (void)localtime_r(&clock_now, &tm);
    (void)strftime(now, sizeof now, "%H:%M:%S", &tm);
    tui_fill(t, 0, 0, t->w, 1, ' ', TUI_TITLE);
    tui_printf(t, 0, 0, 11, TUI_BADGE, " ztop %s ", ZTOP_VERSION);

    /* The clock never moves; the interval takes the slot before it, and
     * the identity takes what is left. */
    x = t->w - 9;
    tui_printf(t, x, 0, 8, TUI_TITLE, "%s", now);
    if (a->collect_ms > 0)
        (void)snprintf(seg, sizeof seg, "%ds %dms", a->interval, a->collect_ms);
    else
        (void)snprintf(seg, sizeof seg, "%ds <1ms", a->interval);
    if (x - 3 - (int)strlen(seg) > 12) {
        x -= 2 + (int)strlen(seg);
        tui_printf(t, x, 0, (int)strlen(seg), TUI_TAB_OFF, "%s", seg);
    }
    maxw = x - 3 - 11;
    if (maxw < 6)
        return;
    if (a->paused) {
        tui_printf(t, 11, 0, 9, TUI_WARN, " PAUSED ");
        return;
    }
    if (a->have_sys)
        (void)snprintf(ident, sizeof ident, "%s %s", a->sys.sysname, a->sys.os);
    else
        (void)snprintf(ident, sizeof ident, "%s", a->host);
    tui_printf(t, 11, 0, maxw, TUI_PLAIN, "%s", ident);
}
/* Case-folded substring match, so /csa finds CSAPOOL. */
static bool match(const char *hay, const char *pat) {
    size_t n = strlen(pat);

    if (n == 0)
        return true;
    for (; *hay != '\0'; hay++) {
        size_t i = 0;

        while (i < n && hay[i] != '\0' &&
               tolower((unsigned char)hay[i]) == tolower((unsigned char)pat[i]))
            i++;
        if (i == n)
            return true;
    }
    return false;
}

/* The filter narrows the order array, so every reader of sub_order sees the
 * filtered list and the sort applies to what is left. */
static void order_storage(app *a) {
    const vsm_info *v = &a->info[a->sub];
    int n = 0;

    for (int i = 0; i < v->nsub; i++) {
        if (a->filter[0] != '\0') {
            char key[24];

            if (a->sub == 3)
                (void)snprintf(key, sizeof key, "%u %08X", v->sub[i].id,
                               (unsigned int)v->sub[i].tcb);
            else
                (void)snprintf(key, sizeof key, "%u", v->sub[i].id);
            if (!match(key, a->filter))
                continue;
        }
        a->sub_order[n++] = i;
    }
    a->sub_rows = n;
    sort_info = v;
    sort_key = a->sub_sort;
    sort_dir = a->sub_dir;
    qsort(a->sub_order, (size_t)n, sizeof a->sub_order[0], cmp_sub);
}

/* The area's numbers on the first two rows of the detail pane.  The use
 * percentage carries the threshold colour, and the trend graph sits beside
 * it once five samples make a graph rather than a dot. */
static void storage_head(tui *t, const app *a, tui_rect r) {
    const vsm_info *v = &a->info[a->sub];
    char used[16], freed[16], mapped[16], total[16], use[16], line[64];
    int p = pct(v);
    tui_style us = p < 0    ? TUI_META
                   : p < 70 ? TUI_GOOD
                   : p < 85 ? TUI_WARN
                            : TUI_BAD;

    if (!a->have[a->sub])
        return;
    human(v->used, used, sizeof used);
    human(v->free, freed, sizeof freed);
    human(v->foot, mapped, sizeof mapped);
    if (has_total(v))
        human(v->foot + v->unalloc, total, sizeof total);
    else
        (void)snprintf(total, sizeof total, "-");
    (void)snprintf(line, sizeof line, "used %s  free %s", used, freed);
    tui_printf(t, r.x, r.y, r.w, TUI_PLAIN, "%s", line);
    (void)snprintf(line, sizeof line, "mapped %s  total %s", mapped, total);
    tui_printf(t, r.x, r.y + 1, r.w, TUI_META, "%s", line);
    if (p >= 0) {
        (void)snprintf(use, sizeof use, "use %d%%", p);
        tui_printf(t, r.x, r.y + 2, r.w, us, "%s", use);
        if (a->ntrend[a->sub] >= 5 && r.w > 26) {
            int n = a->ntrend[a->sub];
            int show = n < TUI_SPARK_LEN ? n : TUI_SPARK_LEN;

            tui_sparkline(t, r.x + 9, r.y + 2, a->trend[a->sub] + n - show,
                          show, TUI_ACCENT);
        }
    }
}

static void draw_storage(tui *t, app *a, tui_rect r) {
    char head[24];
    tui_col cols[8];
    static const int col_of[SS_COUNT] = {0, 1, 2, 3, 4, 6};

    order_storage(a);
    (void)memcpy(cols, a->sub == 3 ? pvt_cols : storage_cols, sizeof cols);
    (void)snprintf(head, sizeof head, "%s %s", sub_sort_names[a->sub_sort],
                   a->sub_dir < 0 ? "^" : "v");
    cols[col_of[a->sub_sort]].title = head;
    a->storage.cols = cols;
    if (!a->have[a->sub]) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s: %s", area_upper[a->sub],
                   a->err[a->sub][0] ? a->err[a->sub] : "no data");
        return;
    }
    if (folded(a)) {
        a->storage.cols = pvt_fold_cols;
        a->storage.vp = a->pvt_vp;
        tui_table_draw(t, r, &a->storage, a->npvt, pvt_cell, nullptr, a);
    } else {
        tui_table_draw(t, r, &a->storage, a->sub_rows, storage_cell, nullptr,
                       a);
    }
}

/** @brief An accent heading with a dim rule filling the row, stopped at the
 * panel border. */
static bool have_sec(const app *a) {
    switch (a->sec) {
    case SEC_SYSTEM:
        return a->have_sys;
    case SEC_PAGING:
        return a->have_page;
    case SEC_JOBS:
        return a->have_sys;
    case SEC_PS:
        return a->have_ps;
    case SEC_FS:
        return a->have_fs;
    case SEC_LOG:
        return a->log_on;
    case SEC_STORAGE:
        return true;
    default:
        return a->have[a->sub];
    }
}

static const char *sec_err(const app *a) {
    switch (a->sec) {
    case SEC_SYSTEM:
        return a->sys_err;
    case SEC_PAGING:
        return a->page_err;
    case SEC_JOBS:
        return a->sys_err;
    case SEC_PS:
        return a->ps.err;
    case SEC_FS:
        return a->fs.err;
    case SEC_LOG:
        return a->log_err[0] != '\0' ? a->log_err : "the console is not open";
    default:
        return a->err[a->sub][0] != '\0' ? a->err[a->sub] : "no data";
    }
}

static void row(kvrow *r, const char *label, const char *value, tui_style st) {
    (void)snprintf(r->label, sizeof r->label, "%s", label);
    (void)snprintf(r->value, sizeof r->value, "%s", value);
    r->st = st;
}

/* SYSTEM and PAGING are one label and one value per line.  The strings are
 * formatted once here so the middle pane and the detail pane never disagree
 * about what a field says. */
static int build_rows(const app *a, kvrow *rows, int max) {
    const zsys *z = &a->sys;
    const zpage *p = &a->page;
    char b[48];
    int n = 0;

    if (a->sec == SEC_SYSTEM) {
        const char *mname;

        if (!a->have_sys)
            return 0;
        row(&rows[n++], "system", z->sysname, TUI_ACCENT);
        if (z->sysplex[0] != '\0')
            row(&rows[n++], "sysplex", z->sysplex, TUI_PLAIN);
        if (z->prod_name[0] != '\0' && z->prod_ver[0] != '\0') {
            (void)snprintf(b, sizeof b, "%s %s", z->prod_name, z->prod_ver);
            row(&rows[n++], "product", b, TUI_PLAIN);
        } else {
            row(&rows[n++], "release", z->os, TUI_PLAIN);
        }
        mname = zsys_model_name(z->cpu_type);
        if (z->cpu_type[0] != '\0') {
            if (mname[0] != '\0')
                (void)snprintf(b, sizeof b, "%s (%s)", z->cpu_type, mname);
            else
                (void)snprintf(b, sizeof b, "%s", z->cpu_type);
            row(&rows[n++], "processor", b, TUI_ACCENT);
        }
        if (z->cpu_serial[0] != '\0')
            row(&rows[n++], "cpu serial", z->cpu_serial, TUI_PLAIN);
        if (z->cpus_online > 0) {
            (void)snprintf(b, sizeof b, "%u online", z->cpus_online);
            row(&rows[n++], "cpus", b, TUI_GOOD);
        }
        if (z->lpar_name[0] != '\0') {
            (void)snprintf(b, sizeof b, "%s (#%u)", z->lpar_name, z->lpar_num);
            row(&rows[n++], "lpar", b, TUI_PLAIN);
        }
        if (z->ipl_ok) {
            (void)snprintf(b, sizeof b, "%04u-%02u-%02u %02u:%02u:%02u",
                           z->ipl.year, z->ipl.month, z->ipl.day, z->ipl.hour,
                           z->ipl.minute, z->ipl.second);
        } else {
            (void)snprintf(b, sizeof b, "-");
        }
        row(&rows[n++], "ipl", b, TUI_PLAIN);
        if (z->ipl_vol[0] != '\0') {
            (void)snprintf(b, sizeof b, "%s (%s)", z->ipl_vol, z->ipl_dev);
            row(&rows[n++], "sysres", b, TUI_PLAIN);
        }
        if (z->real_frames > 0)
            human(z->real_frames * 4096ULL, b, sizeof b);
        else
            human(z->real_k * 1024ULL, b, sizeof b);
        row(&rows[n++], "real storage", b, TUI_PLAIN);
        (void)snprintf(b, sizeof b, "%d of %u slots", z->njobs, z->slots);
        row(&rows[n++], "addr spaces", b, TUI_PLAIN);
        return n;
    }

    if (!a->have_page)
        return 0;
    (void)snprintf(b, sizeof b, "%08X", (unsigned int)p->asmvt);
    row(&rows[n++], "asmvt", b, TUI_META);
    (void)snprintf(b, sizeof b, "%s%s", p->common_pds ? "yes" : "no",
                   p->common_full ? ", full" : "");
    row(&rows[n++], "common", b,
        p->common_full  ? TUI_BAD
        : p->common_pds ? TUI_GOOD
                        : TUI_WARN);
    (void)snprintf(b, sizeof b, "%s%s", p->plpa_pds ? "yes" : "no",
                   p->plpa_full ? ", full" : "");
    row(&rows[n++], "plpa", b,
        p->plpa_full  ? TUI_BAD
        : p->plpa_pds ? TUI_GOOD
                      : TUI_WARN);
    row(&rows[n++], "local paging", p->local_paging ? "on" : "off",
        p->local_paging ? TUI_GOOD : TUI_WARN);
    (void)snprintf(b, sizeof b, "%s%s", p->quick_start ? "quick" : "cold",
                   p->warm_start ? ", warm VIO" : "");
    row(&rows[n++], "start", b,
        p->quick_start || p->warm_start ? TUI_WARN : TUI_PLAIN);
    row(&rows[n++], "vio", p->vio_journaling ? "active" : "off",
        p->vio_journaling ? TUI_GOOD : TUI_META);
    (void)snprintf(b, sizeof b, "%u", p->vio_ci);
    row(&rows[n++], "vio intervals", b, TUI_PLAIN);
    (void)max;
    return n;
}

static void draw_rows(tui *t, app *a, tui_rect r) {
    kvrow rows[16];
    int n = build_rows(a, rows, 16);

    if (!have_sec(a)) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", sec_err(a));
        return;
    }
    tui_viewport_clamp(&a->kv_vp, n, r.h);
    for (int i = 0; i < r.h && a->kv_vp.top + i < n; i++) {
        const kvrow *k = &rows[a->kv_vp.top + i];
        bool on = a->kv_vp.top + i == a->kv_vp.sel;
        tui_style st = on ? TUI_TAB_ON : k->st;

        if (on)
            tui_fill(t, r.x, r.y + i, r.w, 1, ' ', TUI_TAB_ON);
        tui_printf(t, r.x, r.y + i, 14, on ? TUI_TAB_ON : TUI_META, "%-14.14s",
                   k->label);
        if (r.w > 15)
            tui_printf(t, r.x + 15, r.y + i, r.w - 15, st, "%.*s", r.w - 15,
                       k->value);
    }
}

static void format_uptime(const zipl *ipl, char *buf, size_t len) {
    struct tm tm = {};
    time_t t_ipl, t_now;
    long diff, days, hrs, mins;

    tm.tm_year = (int)ipl->year - 1900;
    tm.tm_mon = (int)ipl->month - 1;
    tm.tm_mday = (int)ipl->day;
    tm.tm_hour = (int)ipl->hour;
    tm.tm_min = (int)ipl->minute;
    tm.tm_sec = (int)ipl->second;
    tm.tm_isdst = -1;
    t_ipl = mktime(&tm);
    t_now = time(nullptr);
    if (t_ipl == (time_t)-1 || t_now < t_ipl) {
        (void)snprintf(buf, len, "-");
        return;
    }
    diff = (long)(t_now - t_ipl);
    days = diff / 86400;
    hrs = (diff % 86400) / 3600;
    mins = (diff % 3600) / 60;
    if (days > 0)
        (void)snprintf(buf, len, "%ldd %ldh %ldm", days, hrs, mins);
    else
        (void)snprintf(buf, len, "%ldh %ldm", hrs, mins);
}

static void draw_card_bar(tui *t, tui_rect b, int row, int lw,
                          const char *label, int p, const char *note) {
    int y = b.y + row;
    int bw;

    if (row < 0 || row >= b.h || b.w <= lw + 4)
        return;
    tui_printf(t, b.x, y, lw, TUI_META, "%-*.*s", lw, lw, label);
    bw = b.w - lw - 1;
    if (note != nullptr && note[0] != '\0') {
        int nlen = (int)strlen(note);

        if (bw > nlen + 8) {
            tui_progress(t, b.x + lw + 1, y, bw - nlen - 1, p);
            tui_printf(t, b.x + b.w - nlen, y, nlen, TUI_PLAIN, "%s", note);
            return;
        }
    }
    tui_progress(t, b.x + lw + 1, y, bw, p);
}

/* Multi-panel 2x2 SYSTEM dashboard: Identity/OS, Processor/Hardware,
 * IPL/Configuration, and Storage/Workload. */
static void draw_system_dashboard(tui *t, app *a, tui_rect r) {
    const zsys *z = &a->sys;
    tui_rect card[4], b;
    char v[64], v2[32];
    const char *mname;
    int lw = 11;

    if (!a->have_sys) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", a->sys_err);
        return;
    }
    if (r.w < 54 || r.h < 14) {
        draw_rows(t, a, r);
        return;
    }
    tui_grid_2x2(r, card);

    /* Card 0 (TL): Identity & OS */
    tui_box_frame(t, card[0].x, card[0].y, card[0].w, card[0].h, TUI_FRAME,
                  "IDENTITY & OS", TUI_ACCENT);
    b = pane_body(card[0]);
    tui_kv(t, b, 0, lw, "System", z->sysname, TUI_ACCENT);
    tui_kv(t, b, 1, lw, "Sysplex", z->sysplex[0] ? z->sysplex : "-", TUI_PLAIN);
    (void)snprintf(v, sizeof v, "%s  clone %s", z->smfid[0] ? z->smfid : "-",
                   z->clone[0] ? z->clone : "-");
    tui_kv(t, b, 2, lw, "SMF / Clone", v, TUI_PLAIN);
    if (z->prod_name[0] != '\0' && z->prod_ver[0] != '\0')
        (void)snprintf(v, sizeof v, "%s %s", z->prod_name, z->prod_ver);
    else
        (void)snprintf(v, sizeof v, "%s", z->os);
    tui_kv(t, b, 3, lw, "Product", v, TUI_GOOD);
    (void)snprintf(v, sizeof v, "%s / %s", z->prodn[0] ? z->prodn : "-",
                   z->prodi[0] ? z->prodi : "-");
    tui_kv(t, b, 4, lw, "Control/FMID", v, TUI_PLAIN);
    tui_kv(t, b, 5, lw, "Host", z->host[0] ? z->host : "-", TUI_META);

    /* Card 1 (TR): Processor & Hardware */
    tui_box_frame(t, card[1].x, card[1].y, card[1].w, card[1].h, TUI_FRAME,
                  "PROCESSOR & HARDWARE", TUI_ACCENT);
    b = pane_body(card[1]);
    mname = zsys_model_name(z->cpu_type);
    if (z->cpu_type[0] != '\0' && mname[0] != '\0')
        (void)snprintf(v, sizeof v, "%s (%s)", z->cpu_type, mname);
    else if (z->cpu_type[0] != '\0')
        (void)snprintf(v, sizeof v, "%s", z->cpu_type);
    else
        (void)snprintf(v, sizeof v, "%s", z->machine[0] ? z->machine : "-");
    tui_kv(t, b, 0, lw, "Type", v, TUI_ACCENT);
    tui_kv(t, b, 1, lw, "CPU Serial",
           z->cpu_serial[0] ? z->cpu_serial : "-", TUI_PLAIN);
    if (z->cpus_online > 0)
        (void)snprintf(v, sizeof v, "%u online", z->cpus_online);
    else
        (void)snprintf(v, sizeof v, "-");
    tui_kv(t, b, 2, lw, "Processors", v, TUI_GOOD);
    tui_kv(t, b, 3, lw, "CEC Name", z->hw_name[0] ? z->hw_name : "-",
           TUI_PLAIN);
    if (z->lpar_name[0] != '\0')
        (void)snprintf(v, sizeof v, "%s (LPAR #%u)", z->lpar_name, z->lpar_num);
    else
        (void)snprintf(v, sizeof v, "-");
    tui_kv(t, b, 4, lw, "LPAR", v, TUI_PLAIN);
    tui_kv(t, b, 5, lw, "z/VM Guest",
           z->vm_name[0] ? z->vm_name : "native LPAR", TUI_META);

    /* Card 2 (BL): IPL & Configuration */
    tui_box_frame(t, card[2].x, card[2].y, card[2].w, card[2].h, TUI_FRAME,
                  "IPL & CONFIGURATION", TUI_ACCENT);
    b = pane_body(card[2]);
    if (z->ipl_ok) {
        (void)snprintf(v, sizeof v, "%04u-%02u-%02u %02u:%02u:%02u",
                       z->ipl.year, z->ipl.month, z->ipl.day, z->ipl.hour,
                       z->ipl.minute, z->ipl.second);
        format_uptime(&z->ipl, v2, sizeof v2);
    } else {
        (void)snprintf(v, sizeof v, "-");
        (void)snprintf(v2, sizeof v2, "-");
    }
    tui_kv(t, b, 0, lw, "IPL Time", v, TUI_PLAIN);
    tui_kv(t, b, 1, lw, "Uptime", v2, TUI_GOOD);
    if (z->ipl_vol[0] != '\0')
        (void)snprintf(v, sizeof v, "%s (dev %s)", z->ipl_vol, z->ipl_dev);
    else
        (void)snprintf(v, sizeof v, "-");
    tui_kv(t, b, 2, lw, "SYSRES", v, TUI_ACCENT);
    tui_kv(t, b, 3, lw, "LOADPARM", z->loadparm[0] ? z->loadparm : "-",
           TUI_PLAIN);
    (void)snprintf(v, sizeof v, "LOAD%s  NUC %s",
                   z->loadxx[0] ? z->loadxx : "--",
                   z->nucid[0] ? z->nucid : "-");
    tui_kv(t, b, 4, lw, "LOADxx/Nuc", v, TUI_PLAIN);
    tui_kv(t, b, 5, lw, "Master Cat", z->syscat[0] ? z->syscat : "-",
           TUI_META);

    /* Card 3 (BR): Storage & Workload */
    tui_box_frame(t, card[3].x, card[3].y, card[3].w, card[3].h, TUI_FRAME,
                  "STORAGE & WORKLOAD", TUI_ACCENT);
    b = pane_body(card[3]);
    {
        uint64_t real_bytes = z->real_frames > 0 ? z->real_frames * 4096ULL
                                                 : z->real_k * 1024ULL;
        int real_pct = -1;
        int as_pct = z->slots > 0 ? (int)((uint64_t)z->njobs * 100ULL / z->slots)
                                  : -1;
        int tso_cnt = 0;

        for (int i = 0; i < z->njobs; i++)
            if (z->job[i].tsb != 0)
                tso_cnt++;
        human(real_bytes, v, sizeof v);
        if (z->real_frames > 0 && z->avail_frames <= z->real_frames) {
            uint64_t avail_b = z->avail_frames * 4096ULL;
            char ab[16];

            human(avail_b, ab, sizeof ab);
            real_pct = (int)(((z->real_frames - z->avail_frames) * 100ULL) /
                             z->real_frames);
            (void)snprintf(v2, sizeof v2, "%s (%s free)", v, ab);
        } else {
            (void)snprintf(v2, sizeof v2, "%s", v);
        }
        tui_kv(t, b, 0, lw, "Real Mem", v2, TUI_PLAIN);
        draw_card_bar(t, b, 1, lw, "Real Used", real_pct, nullptr);
        (void)snprintf(v, sizeof v, "%d/%u", z->njobs, z->slots);
        draw_card_bar(t, b, 2, lw, "Addr Spaces", as_pct, v);
        (void)snprintf(v, sizeof v, "%d active", tso_cnt);
        tui_kv(t, b, 3, lw, "TSO Users", v, tso_cnt > 0 ? TUI_ACCENT : TUI_META);
        if (a->have[0]) {
            if (a->info[0].unalloc_valid)
                human(a->info[0].unalloc, v, sizeof v);
            else
                v[0] = '\0';
            draw_card_bar(t, b, 4, lw, "CSA Used", pct(&a->info[0]),
                          v[0] ? v : nullptr);
        }
        if (a->have[3]) {
            if (a->info[3].unalloc_valid)
                human(a->info[3].unalloc, v, sizeof v);
            else
                v[0] = '\0';
            draw_card_bar(t, b, 5, lw, "PVT Used", pct(&a->info[3]),
                          v[0] ? v : nullptr);
        }
    }
}

static void draw_jobs(tui *t, app *a, tui_rect r) {
    char head[24];
    tui_col cols[5];
    int scol;

    if (a->have_sys) {
        int n = 0;

        for (int i = 0; i < a->sys.njobs; i++) {
            const jes_job *jj = find_jes_job(a, a->sys.job[i].name);
            char key[48];

            (void)snprintf(key, sizeof key, "%u %s %s %s", a->sys.job[i].asid,
                           a->sys.job[i].name,
                           jj != nullptr ? jj->type : "AS",
                           jj != nullptr ? jj->jobid : "");
            if (match(key, a->filter))
                a->job_order[n++] = i;
        }
        a->job_rows = n;
        sort_sys = &a->sys;
        sort_key = a->job_sort;
        sort_dir = a->job_dir;
        qsort(a->job_order, (size_t)n, sizeof a->job_order[0], cmp_job);
        (void)memcpy(cols, job_cols, sizeof cols);
        (void)snprintf(head, sizeof head, "%s %s", job_sort_names[a->job_sort],
                       a->job_dir < 0 ? "^" : "v");
        scol = a->job_sort == JS_ADDR ? 4 : a->job_sort;
        cols[scol].title = head;
        a->jobs.cols = cols;
        a->jobs.ncols = 5;
    }
    if (!a->have_sys) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", a->sys_err);
        return;
    }
    tui_table_draw(t, r, &a->jobs, a->job_rows, job_cell, nullptr, a);
}

/* ---- the detail pane ---- */

/* One label and one value, the shape every detail view shares. */
typedef struct field {
    const char *k;
    const char *v;
    tui_style st;
} field;

static void draw_fields(tui *t, tui_rect r, const field *f, int n) {
    for (int i = 0; i < n && i < r.h; i++) {
        tui_printf(t, r.x, r.y + i, 11, TUI_LABEL, "%-11.11s", f[i].k);
        if (r.w > 11)
            tui_printf(t, r.x + 11, r.y + i, r.w - 11, f[i].st, "%.*s",
                       r.w - 11, f[i].v);
    }
}

/* One subpool.  The popup and the detail pane share this body. */
static void subpool_fields(tui *t, const app *a, tui_rect r, int idx) {
    const vsm_info *v = &a->info[a->sub];
    const vsm_subpool *s = &v->sub[idx];
    char key[16], blocks[16], used[16], freed[16], mapped[16], largest[16];
    char below[16], above[16], where[32];
    field f[9];

    human(s->used, used, sizeof used);
    human(s->free, freed, sizeof freed);
    human(s->foot, mapped, sizeof mapped);
    human(s->largest, largest, sizeof largest);
    human(s->below, below, sizeof below);
    human(s->above, above, sizeof above);
    (void)snprintf(key, sizeof key, "%u", s->key);
    (void)snprintf(blocks, sizeof blocks, "%u", s->blocks);
    if (v->area == VSM_PVT)
        (void)snprintf(where, sizeof where, "%08X", (unsigned int)s->tcb);
    else
        (void)snprintf(where, sizeof where, "%08X-%08X", (unsigned int)s->lo,
                       (unsigned int)s->hi);
    f[0] = (field){"key", key, TUI_PLAIN};
    f[1] = (field){"blocks", blocks, TUI_PLAIN};
    f[2] = (field){"used", used, TUI_PLAIN};
    f[3] = (field){"below 16M", below, TUI_PLAIN};
    f[4] = (field){"above 16M", above, TUI_PLAIN};
    f[5] = (field){"free", freed, TUI_PLAIN};
    f[6] = (field){"mapped", mapped, TUI_PLAIN};
    f[7] = (field){"largest", largest, TUI_PLAIN};
    f[8] = (field){v->area == VSM_PVT ? "tcb" : "address", where, TUI_PLAIN};
    draw_fields(t, r, f, 9);
}

/* One folded TCB row: its totals, then the subpools that make them up. */
static void tcb_fields(tui *t, const app *a, tui_rect r, int row) {
    const vsm_info *v = &a->info[3];
    const pvt_row *p = &a->pvt[row];
    char used[16], below[16], above[16], subs[16], tcb[16];
    field f[5];
    int line;

    human(p->used, used, sizeof used);
    human(p->below, below, sizeof below);
    human(p->above, above, sizeof above);
    (void)snprintf(subs, sizeof subs, "%u", p->nsub);
    (void)snprintf(tcb, sizeof tcb, "%08X", (unsigned int)p->tcb);
    f[0] = (field){"tcb", tcb, TUI_ACCENT};
    f[1] = (field){"subpools", subs, TUI_PLAIN};
    f[2] = (field){"used", used, TUI_PLAIN};
    f[3] = (field){"below 16M", below, TUI_PLAIN};
    f[4] = (field){"above 16M", above, TUI_PLAIN};
    draw_fields(t, r, f, 5);
    line = r.y + 6;
    if (line < r.y + r.h)
        tui_printf(t, r.x, line++, r.w, TUI_LABEL, "subpools");
    for (int i = 0; i < v->nsub && line < r.y + r.h; i++) {
        const vsm_subpool *s = &v->sub[i];
        char u[16], b[16], ab[16];

        if (s->tcb != p->tcb)
            continue;
        human(s->used, u, sizeof u);
        human(s->below, b, sizeof b);
        human(s->above, ab, sizeof ab);
        tui_printf(t, r.x, line++, r.w, TUI_PLAIN, "%2u %8s %s%s", s->id, u,
                   b[0] == '0' ? "" : "<16M ", ab[0] == '0' ? "" : ">16M");
    }
}

static void draw_popup(tui *t, app *a) {
    tui_rect r = {(t->w - 46) / 2, (t->h - 13) / 2, 46, 13};
    const vsm_info *v = &a->info[a->sub];
    char title[32];

    if (r.x < 0)
        r.x = 0;
    if (r.y < 0)
        r.y = 0;
    if (a->tcb_popup) {
        if (a->pvt_vp.sel >= a->npvt)
            return;
        (void)snprintf(title, sizeof title, "TCB %08X",
                       (unsigned int)a->pvt[a->pvt_vp.sel].tcb);
        tui_fill(t, r.x, r.y, r.w, r.h, ' ', TUI_PLAIN);
        tui_box_frame(t, r.x, r.y, r.w, r.h, TUI_FRAME, title, TUI_ACCENT);
        tcb_fields(t, a, tui_inset(r, 2, 2), a->pvt_vp.sel);
    } else if (v->nsub > 0) {
        (void)snprintf(title, sizeof title, "subpool %u",
                       v->sub[a->sub_order[a->storage.vp.sel]].id);
        tui_fill(t, r.x, r.y, r.w, r.h, ' ', TUI_PLAIN);
        tui_box_frame(t, r.x, r.y, r.w, r.h, TUI_FRAME, title, TUI_ACCENT);
        subpool_fields(t, a, tui_inset(r, 2, 2),
                       a->sub_order[a->storage.vp.sel]);
    } else {
        return;
    }
    if (r.h >= 4)
        tui_printf(t, r.x + 2, r.y + r.h - 2, r.w - 4, TUI_META,
                   "any key closes");
}

static void draw_help(tui *t, const app *a) {
    char title[48];

    (void)snprintf(title, sizeof title, "KEYS: %s", sec_names[a->sec]);
    tui_keymap_help_tab(t, keymap, KEYMAP_COUNT, a->sec, title);
}

/* Switch section, and do what that section costs to open: a USS read, or
 * opening the console.  tab and sub are derived, so the collector and the
 * sort/filter code keep working on the area they always did. */
static void set_sec(app *a, int sec) {
    a->sec = sec;
    a->tab = sec_tab[sec];
    a->sub = sec_sub[sec];
    if (sec <= SEC_PVT)
        a->sto_open = true; /* a digit or a command reveals its group */
    if (sec == SEC_PS) {
        a->have_ps = uss_ps_read(&a->ps);
        build_ps_tree(a);
    } else if (sec == SEC_FS)
        a->have_fs = uss_fs_read(&a->fs);
    else if (sec == SEC_LOG) {
        if (!a->log_on)
            log_start(a);
        log_poll(a);
    } else if (sec == SEC_JOBS || sec == SEC_SPOOL) {
        if (!a->have_jjobs)
            spool_refresh_jobs(a);
    } else if (sec == SEC_SUBSYS) {
        if (!a->have_subsys)
            subsys_refresh(a);
    } else if (sec == SEC_APF) {
        if (!a->have_apf)
            apf_refresh(a);
    } else if (sec == SEC_LNKLST) {
        if (!a->have_lnklst)
            lnklst_refresh(a);
    } else if (sec == SEC_SYM) {
        if (!a->have_syms)
            syms_refresh(a);
    } else if (sec == SEC_USERS) {
        users_refresh(a);
    } else if (sec == SEC_TCB) {
        tcb_refresh(a);
    }
}

/* A filter edit re-runs the orders, because every reader indexes through
 * them: the table, the detail line, the popup and the mouse. */
static void filter_changed(app *a) {
    (void)snprintf(a->filter, sizeof a->filter, "%s", a->fin.buf);
    order_storage(a);
    build_pvt(a);
    filter_spool(a);
    filter_subsys(a);
    filter_apf(a);
    filter_lnklst(a);
    filter_syms(a);
    filter_users(a);
    a->storage.vp.sel = 0;
    a->storage.vp.top = 0;
    a->pvt_vp.sel = 0;
    a->pvt_vp.top = 0;
    a->jobs.vp.sel = 0;
    a->jobs.vp.top = 0;
    a->sj_tbl.vp.sel = 0;
    a->sj_tbl.vp.top = 0;
    a->ss_tbl.vp.sel = 0;
    a->ss_tbl.vp.top = 0;
    a->apf_tbl.vp.sel = 0;
    a->apf_tbl.vp.top = 0;
    a->lnk_tbl.vp.sel = 0;
    a->lnk_tbl.vp.top = 0;
    a->sym_tbl.vp.sel = 0;
    a->sym_tbl.vp.top = 0;
    a->user_tbl.vp.sel = 0;
    a->user_tbl.vp.top = 0;
}

/* ---- the command line ---- */

/* One row per command.  The run path, Tab completion and the hint row all
 * read this table, so a name cannot be in one and missing from another.
 * A sec of 0 or more is a section; a negative sec is one of the ACT_*
 * actions below, so those values must all stay negative. */
enum {
    ACT_SORT = -1,
    ACT_FILTER = -2,
    ACT_INTERVAL = -3,
    ACT_REFRESH = -4,
    ACT_FOLD = -5,
    ACT_PAUSE = -6,
    ACT_HELP = -7,
    ACT_QUIT = -8,
    ACT_CMD = -9,
    ACT_KILL = -10,
    ACT_CANCEL = -11,
    ACT_HOLD = -12,
    ACT_RELEASE = -13,
    ACT_PURGE = -14,
};

typedef struct command {
    const char *name;
    const char *alias; /* an older spelling, still accepted */
    const char *arg;   /* what follows the name, "" if nothing */
    const char *help;
    int sec;
} command;

static const command commands[] = {
    {"csa", nullptr, "", "the CSA subpools", SEC_CSA},
    {"sqa", nullptr, "", "the SQA subpools", SEC_SQA},
    {"lsqa", nullptr, "", "the LSQA subpools", SEC_LSQA},
    {"pvt", nullptr, "", "the private-area subpools", SEC_PVT},
    {"sys", "system", "", "system, IPL and real storage", SEC_SYSTEM},
    {"as", "da", "", "MVS address spaces (ASVT/ASCB)", SEC_JOBS},
    {"addr", nullptr, "", "MVS address spaces (ASVT/ASCB)", SEC_JOBS},
    {"jobs", "st", "", "JES2 jobs, spool DDs and output", SEC_SPOOL},
    {"spool", nullptr, "", "JES2 jobs, spool DDs and output", SEC_SPOOL},
    {"page", "paging", "", "auxiliary storage", SEC_PAGING},
    {"ps", nullptr, "", "processes", SEC_PS},
    {"fs", nullptr, "", "file systems", SEC_FS},
    {"log", "console", "", "the MCS console", SEC_LOG},
    {"subsys", "ssi", "", "MVS subsystems (SSCVT/SSCT)", SEC_SUBSYS},
    {"apf", nullptr, "", "APF-authorized libraries (CSVAPF)", SEC_APF},
    {"lnk", "lnklst", "", "active LNKLST concatenation (LLT)", SEC_LNKLST},
    {"linklist", nullptr, "", "active LNKLST concatenation (LLT)", SEC_LNKLST},
    {"sym", "symbols", "", "static system symbols (SYMBT)", SEC_SYM},
    {"users", "who", "", "online TSO and USS users", SEC_USERS},
    {"tso", nullptr, "", "online TSO and USS users", SEC_USERS},
    {"tcb", "tcbs", "", "TCB task tree (ASCB/ASXB)", SEC_TCB},
    {"sort", nullptr, "<column>", "sort this table", ACT_SORT},
    {"filter", nullptr, "<text>", "filter, empty clears", ACT_FILTER},
    {"interval", nullptr, "<seconds>", "refresh 1..60 s", ACT_INTERVAL},
    {"refresh", nullptr, "", "collect now", ACT_REFRESH},
    {"fold", nullptr, "", "fold the private area by TCB", ACT_FOLD},
    {"pause", nullptr, "", "pause or resume", ACT_PAUSE},
    {"cmd", "/", "<mvs-cmd>", "issue MVS console command (MGCRE)", ACT_CMD},
    {"kill", nullptr, "[sig]", "signal selected process in PS", ACT_KILL},
    {"hold", nullptr, "", "hold selected JES2 job ($H)", ACT_HOLD},
    {"release", nullptr, "", "release selected JES2 job ($A)", ACT_RELEASE},
    {"cancel", nullptr, "", "cancel selected job", ACT_CANCEL},
    {"purge", nullptr, "", "purge selected JES2 job ($P)", ACT_PURGE},
    {"help", nullptr, "", "keys and sections", ACT_HELP},
    {"quit", "q", "", "leave ztop", ACT_QUIT},
};
enum { COMMAND_COUNT = (int)(sizeof commands / sizeof commands[0]) };

static const command *command_of(const char *word) {
    for (int i = 0; i < COMMAND_COUNT; i++)
        if (strcmp(word, commands[i].name) == 0 ||
            (commands[i].alias != nullptr &&
             strcmp(word, commands[i].alias) == 0))
            return &commands[i];
    return nullptr;
}

/* The names that start with p: how many, the first, and the longest prefix
 * they share.  Tab inserts the prefix; the hint row lists the matches. */
static const command *command_prefix(const char *p, size_t plen, size_t *common,
                                     int *count) {
    const command *first = nullptr;
    size_t lcp = 0;

    *count = 0;
    *common = 0;
    for (int i = 0; i < COMMAND_COUNT; i++) {
        const char *name = commands[i].name;

        if (plen > 0 && strncmp(name, p, plen) != 0)
            continue;
        if (*count == 0) {
            first = &commands[i];
            lcp = strlen(name);
        } else {
            size_t k = 0;

            while (k < lcp && name[k] == first->name[k])
                k++;
            lcp = k;
        }
        (*count)++;
    }
    if (*count > 0)
        *common = lcp;
    return first;
}

/* Tab completes the command word: the shared prefix of every match, or the
 * one match and its space.  Only at the end of the line, and only the
 * word: splitting an argument is a different feature. */
static void complete_command(app *a) {
    tui_input *in = &a->cin;
    const command *first;
    size_t common, plen;
    int count;

    plen = strcspn(in->buf, " ");
    if (in->buf[plen] != '\0' || in->pos != in->len)
        return;
    first = command_prefix(in->buf, plen, &common, &count);
    if (count == 0)
        return;
    if (count == 1) {
        (void)snprintf(in->buf, sizeof in->buf, "%s ", first->name);
    } else {
        for (size_t i = plen; i < common; i++)
            in->buf[i] = first->name[i];
        in->buf[common] = '\0';
    }
    in->len = (int)strlen(in->buf);
    in->pos = in->len;
}

/* The row above the command line while it has the keys: the one match with
 * its argument and help, or the names that still fit. */
static void draw_cmd_hint(tui *t, const app *a) {
    const char *typed = a->cin.buf;
    size_t plen = strcspn(typed, " ");
    const command *first;
    size_t common;
    int count, x = 1;

    tui_fill(t, 0, t->h - 2, t->w, 1, ' ', TUI_BAR);
    first = command_prefix(typed, plen, &common, &count);
    if (count == 1 && typed[plen + strspn(typed + plen, " ")] == '\0') {
        char line[64];

        (void)snprintf(line, sizeof line, "%s %s", first->name, first->arg);
        tui_printf(t, 1, t->h - 2, t->w - 2, TUI_ACCENT, "%s", line);
        tui_printf(t, 2 + (int)strlen(line), t->h - 2, t->w - 2, TUI_META, "%s",
                   first->help);
        return;
    }
    if (count == 0) {
        tui_printf(
            t, 1, t->h - 2, t->w - 2, typed[0] == '\0' ? TUI_META : TUI_BAD,
            typed[0] == '\0' ? "Tab completes, Enter runs" : "no such command");
        return;
    }
    for (int i = 0; i < COMMAND_COUNT; i++) {
        int n = (int)strlen(commands[i].name) + 1;

        if (strncmp(commands[i].name, typed, plen) != 0)
            continue;
        if (x + n >= t->w)
            break;
        tui_printf(t, x, t->h - 2, n, TUI_KEYCAP, "%s", commands[i].name);
        x += n;
    }
}

/* sort <column>: the same tables the s key cycles, named so a command can
 * ask for one column.  An unknown or missing column prints what there is. */
static void sort_command(app *a, const char *arg) {
    bool sto = a->sec <= SEC_PVT;
    const char *const *names;
    int n, *key;
    size_t off;

    if (!sto && a->sec != SEC_JOBS) {
        (void)snprintf(a->note, sizeof a->note,
                       "sort: only storage and jobs have columns");
        return;
    }
    names = sto ? sub_sort_names : job_sort_names;
    n = sto ? SS_COUNT : JS_COUNT;
    key = sto ? &a->sub_sort : &a->job_sort;
    for (int i = 0; i < n; i++)
        if (strcmp(arg, names[i]) == 0) {
            *key = i;
            if (sto)
                a->sub_dir = 1;
            else
                a->job_dir = 1;
            return;
        }
    off = (size_t)snprintf(a->note, sizeof a->note, "sort:");
    for (int i = 0; i < n && off < sizeof a->note; i++)
        off += (size_t)snprintf(a->note + off, sizeof a->note - off, " %s",
                                names[i]);
}

static void interval_command(app *a, const char *arg) {
    char *end;
    long v = strtol(arg, &end, 10);

    if (*arg == '\0' || *end != '\0' || v < 1 || v > 60) {
        (void)snprintf(a->note, sizeof a->note, "interval: 1 to 60 seconds");
        return;
    }
    a->interval = (int)v;
    a->tapp->tick_ms = a->interval * 1000;
    (void)snprintf(a->note, sizeof a->note, "interval %d s", a->interval);
}

/* filter <text>: the same buffer the / line edits, so a command and a
 * filter keystroke cannot disagree.  Empty text clears it. */
static void filter_command(app *a, const char *arg) {
    (void)snprintf(a->fin.buf, sizeof a->fin.buf, "%s", arg);
    a->fin.len = (int)strlen(a->fin.buf);
    a->fin.pos = a->fin.len;
    filter_changed(a);
    if (arg[0] == '\0')
        (void)snprintf(a->note, sizeof a->note, "filter cleared");
    else
        (void)snprintf(a->note, sizeof a->note, "filter %s", arg);
}

static const char *sig_name(int sig) {
    switch (sig) {
    case SIGTERM:
        return "SIGTERM";
    case SIGKILL:
        return "SIGKILL";
    case SIGHUP:
        return "SIGHUP";
    case SIGINT:
        return "SIGINT";
    case SIGQUIT:
        return "SIGQUIT";
    case SIGUSR1:
        return "SIGUSR1";
    case SIGUSR2:
        return "SIGUSR2";
    default:
        return "SIG";
    }
}

static bool parse_sig(const char *arg, int *out) {
    char *end;
    long v;

    if (arg[0] == '\0' || strcmp(arg, "term") == 0 || strcmp(arg, "sigterm") == 0) {
        *out = SIGTERM;
        return true;
    }
    if (strcmp(arg, "kill") == 0 || strcmp(arg, "sigkill") == 0) {
        *out = SIGKILL;
        return true;
    }
    if (strcmp(arg, "hup") == 0 || strcmp(arg, "sighup") == 0) {
        *out = SIGHUP;
        return true;
    }
    if (strcmp(arg, "int") == 0 || strcmp(arg, "sigint") == 0) {
        *out = SIGINT;
        return true;
    }
    if (strcmp(arg, "quit") == 0 || strcmp(arg, "sigquit") == 0) {
        *out = SIGQUIT;
        return true;
    }
    if (strcmp(arg, "usr1") == 0 || strcmp(arg, "sigusr1") == 0) {
        *out = SIGUSR1;
        return true;
    }
    if (strcmp(arg, "usr2") == 0 || strcmp(arg, "sigusr2") == 0) {
        *out = SIGUSR2;
        return true;
    }
    v = strtol(arg, &end, 10);
    if (*end == '\0' && v > 0 && v < 64) {
        *out = (int)v;
        return true;
    }
    return false;
}

static void ps_ask_kill(app *a, int sig) {
    const uss_proc *p = ps_selected_proc(a);

    if (a->sec != SEC_PS || p == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "kill: select a process in PS");
        return;
    }
    a->confirming = true;
    a->confirm_kind = CFM_KILL;
    a->confirm_pid = p->pid;
    a->confirm_sig = sig;
    (void)snprintf(a->confirm_msg, sizeof a->confirm_msg,
                   "kill pid %d (%s, %s)? [y/N]", p->pid, p->cmd,
                   sig_name(sig));
}

static void job_ask_cancel(app *a) {
    const zjob *j;

    if (a->sec != SEC_JOBS || !a->have_sys || a->job_rows == 0 ||
        a->jobs.vp.sel < 0 || a->jobs.vp.sel >= a->job_rows) {
        (void)snprintf(a->note, sizeof a->note, "cancel: select a job in JOBS");
        return;
    }
    if (!a->log_on) {
        (void)snprintf(a->note, sizeof a->note, "cancel: console not active");
        return;
    }
    j = &a->sys.job[a->job_order[a->jobs.vp.sel]];
    a->confirming = true;
    a->confirm_kind = CFM_CANCEL_AS;
    (void)snprintf(a->confirm_target, sizeof a->confirm_target, "%s", j->name);
    (void)snprintf(a->confirm_msg, sizeof a->confirm_msg,
                   "issue MVS 'C %s' (ASID %u)? [y/N]", j->name,
                   (unsigned)j->asid);
}

static jes_work *spool_work(void) {
#ifdef __MVS__
    struct zarena *z = arena_get();

    return z != nullptr ? &z->jesw : nullptr;
#else
    return nullptr;
#endif
}

static void filter_spool(app *a) {
    int n = 0;

    if (!a->have_jjobs) {
        a->sj_rows = 0;
        return;
    }
    for (int i = 0; i < a->jjobs.njob; i++) {
        const jes_job *j = &a->jjobs.job[i];
        char key[64];

        (void)snprintf(key, sizeof key, "%s %s %s %s %s %s %s", j->name,
                       j->jobid, j->owner, j->type, j->cls, j->phase, j->rc);
        if (match(key, a->filter))
            a->sj_order[n++] = i;
    }
    a->sj_rows = n;
    if (a->sj_tbl.vp.sel >= n)
        a->sj_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

static void filter_subsys(app *a) {
    int n = 0;

    if (!a->have_subsys) {
        a->ss_rows = 0;
        return;
    }
    for (int i = 0; i < a->subsys.nsub; i++) {
        const zsubsys *s = &a->subsys.sub[i];
        char key[32];

        (void)snprintf(key, sizeof key, "%s %s %s", s->name,
                       s->ssvt != 0 ? "ACTIVE" : "INACTIVE",
                       s->primary ? "PRIMARY"
                                  : (s->sscx != 0 ? "DYN" : "STATIC"));
        if (match(key, a->filter))
            a->ss_order[n++] = i;
    }
    a->ss_rows = n;
    if (a->ss_tbl.vp.sel >= n)
        a->ss_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

static void subsys_refresh(app *a) {
    a->have_subsys = zsubsys_read(&a->subsys);
    filter_subsys(a);
}

static void filter_apf(app *a) {
    int n = 0;

    if (!a->have_apf) {
        a->apf_rows = 0;
        return;
    }
    for (int i = 0; i < a->apf.nentry; i++) {
        char key[64];

        (void)snprintf(key, sizeof key, "%s %s", a->apf.entry[i].dsn,
                       a->apf.entry[i].vol);
        if (match(key, a->filter))
            a->apf_order[n++] = i;
    }
    a->apf_rows = n;
    if (a->apf_tbl.vp.sel >= n)
        a->apf_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

static void apf_refresh(app *a) {
#ifdef __MVS__
    struct zarena *z = arena_get();

    a->apf = (zapf_list){};
    a->apf_err[0] = '\0';
    if (z == nullptr) {
        (void)snprintf(a->apf_err, sizeof a->apf_err,
                       "no 31-bit storage for CSVAPF");
        a->have_apf = false;
        filter_apf(a);
        return;
    }
    (void)memset(z->jesw.buf, 0, 256);
    z->jesw.req = (zssi_req){};
    z->jesw.req.op = ZSSI_APF;
    z->jesw.req.ptr = zssi_addr(z->work);
    z->jesw.req.act = 65536;
    z->jesw.req.rbptr = zssi_addr(z->jesw.buf);
    (void)zssi(&z->jesw.req);
    if (z->jesw.req.rc == 0 ||
        (z->jesw.req.rc == 4 &&
         ((unsigned)z->jesw.req.rsn & 0xFFFFu) == 0x0403u)) {
        a->have_apf = zapf_parse(z->work, 65536, &a->apf);
    } else {
        a->have_apf = false;
        (void)snprintf(a->apf_err, sizeof a->apf_err,
                       "CSVAPF LIST failed: rc %d rsn %08X", z->jesw.req.rc,
                       (unsigned)z->jesw.req.rsn);
    }
#else
    a->apf = (zapf_list){};
    a->have_apf = false;
    (void)snprintf(a->apf_err, sizeof a->apf_err, "apf: z/OS only");
#endif
    filter_apf(a);
}

static void filter_lnklst(app *a) {
    int n = 0;

    if (!a->have_lnklst) {
        a->lnk_rows = 0;
        return;
    }
    for (int i = 0; i < a->lnklst.ndsn; i++)
        if (match(a->lnklst.dsn[i], a->filter))
            a->lnk_order[n++] = i;
    a->lnk_rows = n;
    if (a->lnk_tbl.vp.sel >= n)
        a->lnk_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

static void lnklst_refresh(app *a) {
    a->have_lnklst = zlnklst_read(&a->lnklst);
    filter_lnklst(a);
}

static void filter_syms(app *a) {
    int n = 0;

    if (!a->have_syms) {
        a->sym_rows = 0;
        return;
    }
    for (int i = 0; i < a->syms.nsym; i++) {
        char key[80];

        (void)snprintf(key, sizeof key, "%s %s", a->syms.sym[i].name,
                       a->syms.sym[i].value);
        if (match(key, a->filter))
            a->sym_order[n++] = i;
    }
    a->sym_rows = n;
    if (a->sym_tbl.vp.sel >= n)
        a->sym_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

static void syms_refresh(app *a) {
    a->have_syms = zsym_read(&a->syms);
    filter_syms(a);
}

static void filter_users(app *a) {
    int n = 0;

    for (int i = 0; i < a->nusers; i++) {
        const online_user *u = &a->users[i];
        char key[128];

        (void)snprintf(key, sizeof key, "%s %s %s %s", u->user, u->type,
                       u->line, u->host);
        if (match(key, a->filter))
            a->user_order[n++] = i;
    }
    a->user_rows = n;
    if (a->user_tbl.vp.sel >= n)
        a->user_tbl.vp.sel = n > 0 ? n - 1 : 0;
}

/* Combine TSO/E users (ASCBTSB != 0) and USS/SSH users (utmpx). */
static void users_refresh(app *a) {
    a->nusers = 0;
    if (a->have_sys) {
        for (int i = 0; i < a->sys.njobs && a->nusers < MAX_ONLINE_USERS; i++) {
            const zjob *j = &a->sys.job[i];

            if (j->tsb == 0)
                continue;
            online_user *u = &a->users[a->nusers++];
            *u = (online_user){};
            (void)snprintf(u->user, sizeof u->user, "%s", j->name);
            (void)snprintf(u->type, sizeof u->type, "TSO");
            (void)snprintf(u->line, sizeof u->line, "TSU");
            (void)snprintf(u->host, sizeof u->host, "TSO/E");
            u->asid = j->asid;
            u->ascb = j->ascb;
            u->tsb = j->tsb;
        }
    }
    if (uss_users_read(&a->uusers)) {
        for (int i = 0;
             i < a->uusers.nuser && a->nusers < MAX_ONLINE_USERS; i++) {
            const uss_user *src = &a->uusers.user[i];
            online_user *u = &a->users[a->nusers++];

            *u = (online_user){};
            (void)snprintf(u->user, sizeof u->user, "%s", src->user);
            (void)snprintf(u->type, sizeof u->type, "USS");
            (void)snprintf(u->line, sizeof u->line, "%s",
                           src->line[0] ? src->line : "-");
            (void)snprintf(u->host, sizeof u->host, "%s",
                           src->host[0] ? src->host : "-");
            u->pid = src->pid;
            u->login_sec = src->login_sec;
        }
    }
    a->have_users = true;
    filter_users(a);
}

static void user_ask_action(app *a) {
    const online_user *u;

    if (a->sec != SEC_USERS || a->user_rows == 0 || a->user_tbl.vp.sel < 0 ||
        a->user_tbl.vp.sel >= a->user_rows) {
        (void)snprintf(a->note, sizeof a->note, "users: no user selected");
        return;
    }
    u = &a->users[a->user_order[a->user_tbl.vp.sel]];
    if (strcmp(u->type, "TSO") == 0) {
        if (!a->log_on) {
            (void)snprintf(a->note, sizeof a->note,
                           "cancel: console not active");
            return;
        }
        a->confirming = true;
        a->confirm_kind = CFM_CANCEL_USER;
        (void)snprintf(a->confirm_target, sizeof a->confirm_target, "%s",
                       u->user);
        (void)snprintf(a->confirm_msg, sizeof a->confirm_msg,
                       "issue MVS 'C U=%s' (ASID %u)? [y/N]", u->user,
                       (unsigned)u->asid);
    } else if (u->pid > 0) {
        a->confirming = true;
        a->confirm_kind = CFM_KILL;
        a->confirm_pid = u->pid;
        a->confirm_sig = SIGTERM;
        (void)snprintf(a->confirm_msg, sizeof a->confirm_msg,
                       "terminate USS session %s pid %d (SIGTERM)? [y/N]",
                       u->user, u->pid);
    }
}

static const jes_job *spool_selected_job(const app *a) {
    if (!a->have_jjobs || a->sj_rows == 0 || a->sj_tbl.vp.sel < 0 ||
        a->sj_tbl.vp.sel >= a->sj_rows)
        return nullptr;
    return &a->jjobs.job[a->sj_order[a->sj_tbl.vp.sel]];
}

static void spool_refresh_jobs(app *a) {
    a->have_jjobs = jes_list_jobs(spool_work(), &a->jjobs);
    filter_spool(a);
}

static void spool_open_dds(app *a) {
    const jes_job *j = spool_selected_job(a);

    if (j == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "jobs: no job selected");
        return;
    }
    (void)snprintf(a->spool_job, sizeof a->spool_job, "%s %s", j->name,
                   j->jobid);
    a->have_jdds = jes_list_dds(spool_work(), j->jobid, &a->jdds);
    a->sdd_tbl.vp = (tui_viewport){};
    a->spool_lvl = 1;
}

static bool spool_load_file(app *a) {
    const jes_dd *d;

    if (!a->have_jdds || a->jdds.ndd == 0 || a->sdd_tbl.vp.sel < 0 ||
        a->sdd_tbl.vp.sel >= a->jdds.ndd) {
        (void)snprintf(a->note, sizeof a->note, "spool: no DD selected");
        return false;
    }
    d = &a->jdds.dd[a->sdd_tbl.vp.sel];
    (void)snprintf(a->spool_dd, sizeof a->spool_dd, "%s %s", d->ddname,
                   d->dsname);
    a->have_jspool = jes_read_spool(spool_work(), d->dsname, &a->jspool);
    a->sp_vp = (tui_viewport){};
    a->spool_col = 0;
    return true;
}

static void spool_open_file(app *a) {
    if (spool_load_file(a))
        a->spool_lvl = 2;
}

/* Open the foreground SDSF-style spool DD modal for the selected job on
 * page 3 (JOBS).  Matches the address space's job name against JES2 SSI 80
 * jobs (preferring an active/executing job if several share the name). */
static void spool_open_dds_modal(app *a) {
    const jes_job *j = spool_selected_job(a);

    if (j == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "jobs: no job selected");
        return;
    }
    (void)snprintf(a->spool_job, sizeof a->spool_job, "%s %s", j->name,
                   j->jobid);
    a->have_jdds = jes_list_dds(spool_work(), j->jobid, &a->jdds);
    a->sdd_tbl.vp = (tui_viewport){};
    a->spool_col = 0;
    a->spool_modal = 1;
}

static void job_open_spool_modal(app *a) {
    const char *jname;
    const jes_job *best;

    if (!a->have_sys || a->job_rows == 0 || a->jobs.vp.sel < 0 ||
        a->jobs.vp.sel >= a->job_rows) {
        (void)snprintf(a->note, sizeof a->note, "spool: no job selected");
        return;
    }
    jname = a->sys.job[a->job_order[a->jobs.vp.sel]].name;
    a->have_jjobs = jes_list_jobs(spool_work(), &a->jjobs);
    if (!a->have_jjobs) {
        (void)snprintf(a->note, sizeof a->note, "%s",
                       a->jjobs.err[0] != '\0' ? a->jjobs.err
                                               : "spool: JES2 unavailable");
        return;
    }
    best = find_jes_job(a, jname);
    if (best == nullptr) {
        (void)snprintf(a->note, sizeof a->note,
                       "%s is an MVS address space (no JES2 spool)", jname);
        return;
    }
    (void)snprintf(a->spool_job, sizeof a->spool_job, "%s %s", best->name,
                   best->jobid);
    a->have_jdds = jes_list_dds(spool_work(), best->jobid, &a->jdds);
    a->sdd_tbl.vp = (tui_viewport){};
    a->spool_col = 0;
    a->spool_modal = 1;
}

static void spool_ask_mod(app *a, int kind, const char *verb) {
    const jes_job *j =
        (a->sec == SEC_SPOOL && a->spool_lvl == 0) ? spool_selected_job(a)
                                                   : nullptr;

    if (j == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "%s: select a job in JOBS",
                       verb);
        return;
    }
    a->confirming = true;
    a->confirm_kind = kind;
    (void)snprintf(a->confirm_target, sizeof a->confirm_target, "%s", j->jobid);
    (void)snprintf(a->confirm_msg, sizeof a->confirm_msg,
                   "%s %s (%s)? [y/N]", verb, j->jobid, j->name);
}

static void confirm_exec(app *a) {
    int k = a->confirm_kind;

    a->confirming = false;
    a->confirm_kind = CFM_NONE;
    if (k == CFM_KILL) {
        if (kill((pid_t)a->confirm_pid, a->confirm_sig) == 0) {
            (void)snprintf(a->note, sizeof a->note, "sent %s (%d) to pid %d",
                           sig_name(a->confirm_sig), a->confirm_sig,
                           a->confirm_pid);
            a->have_ps = uss_ps_read(&a->ps);
        } else {
            (void)snprintf(a->note, sizeof a->note, "kill %d: %s",
                           a->confirm_pid, strerror(errno));
        }
    } else if (k == CFM_CANCEL_AS) {
        char mvs[48];

        (void)snprintf(mvs, sizeof mvs, "C %s", a->confirm_target);
        log_cmd(a, mvs);
    } else if (k == CFM_CANCEL_USER) {
        char mvs[48];

        (void)snprintf(mvs, sizeof mvs, "C U=%s", a->confirm_target);
        log_cmd(a, mvs);
    } else if (k == CFM_JOB_HOLD || k == CFM_JOB_REL || k == CFM_JOB_CAN ||
               k == CFM_JOB_PURGE) {
        int act = k == CFM_JOB_HOLD    ? ZSSI_HOLD
                  : k == CFM_JOB_REL   ? ZSSI_RELEASE
                  : k == CFM_JOB_CAN   ? ZSSI_CANCEL
                                       : ZSSI_PURGE;

        (void)jes_modify_job(spool_work(), a->confirm_target, act, a->note,
                             sizeof a->note);
        spool_refresh_jobs(a);
    }
}

static void run_command(app *a, const char *cmd) {
    char raw[160];
    char c[160];
    char word[16];
    char *arg, *raw_arg;
    const command *hit;
    size_t n, alen;

    (void)snprintf(raw, sizeof raw, "%s", cmd);
    raw_arg = raw;
    while (*raw_arg == ' ')
        raw_arg++;
    /* SDSF-style :/ <MVS command> shortcut. */
    if (*raw_arg == '/') {
        raw_arg++;
        while (*raw_arg == ' ')
            raw_arg++;
        log_cmd(a, raw_arg);
        return;
    }
    (void)snprintf(c, sizeof c, "%s", raw_arg);
    for (char *q = c; *q != '\0'; q++)
        *q = (char)tolower((unsigned char)*q);
    arg = c;
    n = strcspn(arg, " ");
    if (n == 0 || n >= sizeof word) {
        (void)snprintf(a->note, sizeof a->note, "no such command");
        return;
    }
    (void)memcpy(word, arg, n);
    word[n] = '\0';
    arg += n;
    raw_arg += n;
    while (*arg == ' ') {
        arg++;
        raw_arg++;
    }
    alen = strlen(arg);
    while (alen > 0 && arg[alen - 1] == ' ')
        arg[--alen] = '\0';
    alen = strlen(raw_arg);
    while (alen > 0 && raw_arg[alen - 1] == ' ')
        raw_arg[--alen] = '\0';

    hit = command_of(word);
    if (hit == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "no such command: %s", word);
        return;
    }
    if (hit->sec >= 0) {
        set_sec(a, hit->sec);
        a->pane = 1;
        return;
    }
    switch (hit->sec) {
    case ACT_SORT:
        sort_command(a, arg);
        break;
    case ACT_FILTER:
        filter_command(a, arg);
        break;
    case ACT_INTERVAL:
        interval_command(a, arg);
        break;
    case ACT_REFRESH:
        collect(a);
        break;
    case ACT_FOLD:
        set_sec(a, SEC_PVT);
        a->pvt_fold = !a->pvt_fold;
        break;
    case ACT_PAUSE:
        a->paused = !a->paused;
        break;
    case ACT_CMD:
        log_cmd(a, raw_arg);
        break;
    case ACT_KILL: {
        int sig = SIGTERM;

        if (!parse_sig(arg, &sig)) {
            (void)snprintf(a->note, sizeof a->note,
                           "kill: unknown signal '%s'", arg);
            break;
        }
        ps_ask_kill(a, sig);
        break;
    }
    case ACT_HOLD:
        spool_ask_mod(a, CFM_JOB_HOLD, "hold");
        break;
    case ACT_RELEASE:
        spool_ask_mod(a, CFM_JOB_REL, "release");
        break;
    case ACT_CANCEL:
        if (a->sec == SEC_SPOOL)
            spool_ask_mod(a, CFM_JOB_CAN, "cancel");
        else
            job_ask_cancel(a);
        break;
    case ACT_PURGE:
        spool_ask_mod(a, CFM_JOB_PURGE, "purge");
        break;
    case ACT_HELP:
        a->help = true;
        break;
    case ACT_QUIT:
        a->tapp->quit = true;
        break;
    }
}

static const tui_col ps_cols[] = {
    {"PID", 9, true}, {"PPID", 9, true}, {"UID", 7, true},
    {"ST", 3, false}, {"CPU", 9, true},  {"COMMAND", 44, false},
};

static const tui_col fs_cols[] = {
    {"MOUNT", 28, false}, {"TYPE", 9, false}, {"SIZE", 9, true},
    {"FREE", 9, true},    {"USED", 5, true},  {"RO", 2, false},
    {"FS", 45, false},
};

static void ps_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const uss_proc *p;

    if (row >= a->ps.nproc) {
        buf[0] = '\0';
        return;
    }
    p = &a->ps.proc[row];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%d", p->pid);
        break;
    case 1:
        (void)snprintf(buf, len, "%d", p->ppid);
        break;
    case 2:
        (void)snprintf(buf, len, "%d", p->uid);
        break;
    case 3:
        (void)snprintf(buf, len, "%c%s", p->st, p->swapped ? "S" : "");
        break;
    case 4:
        (void)snprintf(buf, len, "%lu.%02lu", p->cpu_ms / 1000,
                       (p->cpu_ms % 1000) / 10);
        break;
    default:
        (void)snprintf(buf, len, "%s", p->cmd);
        break;
    }
}

static void fs_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const uss_fs *f;
    char b[16];

    if (row >= a->fs.nfs) {
        buf[0] = '\0';
        return;
    }
    f = &a->fs.fs[row];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%s", f->mount);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", f->type);
        break;
    case 2:
        human(f->kb_total * 1024, b, sizeof b);
        (void)snprintf(buf, len, "%s", f->ok ? b : "-");
        break;
    case 3:
        human(f->kb_free * 1024, b, sizeof b);
        (void)snprintf(buf, len, "%s", f->ok ? b : "-");
        break;
    case 4:
        if (f->pct < 0)
            (void)snprintf(buf, len, "-");
        else
            (void)snprintf(buf, len, "%d%%", f->pct);
        break;
    case 5:
        (void)snprintf(buf, len, "%s", f->rdonly ? "ro" : "rw");
        break;
    default:
        (void)snprintf(buf, len, "%s", f->fsname);
        break;
    }
}

static const uss_proc *ps_selected_proc(const app *a) {
    if (!a->have_ps || a->ps.nproc == 0)
        return nullptr;
    if (a->ps_tree_mode) {
        const tui_tree_node *nd = tui_tree_selected(&a->ps_tree);

        if (nd == nullptr || nd->user_id < 0 || nd->user_id >= a->ps.nproc)
            return nullptr;
        return &a->ps.proc[nd->user_id];
    }
    if (a->pst.vp.sel < 0 || a->pst.vp.sel >= a->ps.nproc)
        return nullptr;
    return &a->ps.proc[a->pst.vp.sel];
}

static void ps_tree_add(app *a, int pi, int parent_node, int depth,
                        bool *placed) {
    const uss_proc *p;
    int node_idx;

    if (depth > 16 || a->ps_tree.count >= TUI_TREE_MAX || placed[pi])
        return;
    placed[pi] = true;
    p = &a->ps.proc[pi];
    node_idx = a->ps_tree.count++;
    tui_tree_node *nd = &a->ps_tree.node[node_idx];

    *nd = (tui_tree_node){
        .parent = parent_node,
        .depth = depth,
        .expanded = true,
        .style = p->st == 'R' ? TUI_GOOD : TUI_PLAIN,
        .user_id = pi,
    };
    (void)snprintf(nd->label, sizeof nd->label, "%d %s", p->pid, p->cmd);
    (void)snprintf(nd->meta, sizeof nd->meta, "uid=%d st=%c%s cpu=%lu.%02lus",
                   p->uid, p->st, p->swapped ? "S" : "", p->cpu_ms / 1000,
                   (p->cpu_ms % 1000) / 10);
    for (int i = 0; i < a->ps.nproc; i++)
        if (!placed[i] && a->ps.proc[i].ppid == p->pid &&
            a->ps.proc[i].pid != p->pid)
            ps_tree_add(a, i, node_idx, depth + 1, placed);
}

static void build_ps_tree(app *a) {
    bool placed[USS_MAX_PS];

    a->ps_tree.count = 0;
    if (!a->have_ps || a->ps.nproc == 0) {
        tui_tree_rebuild(&a->ps_tree);
        return;
    }
    (void)memset(placed, 0, sizeof placed);
    for (int i = 0; i < a->ps.nproc; i++) {
        bool has_parent = false;

        for (int j = 0; j < a->ps.nproc; j++) {
            if (j != i && a->ps.proc[j].pid == a->ps.proc[i].ppid) {
                has_parent = true;
                break;
            }
        }
        if (!has_parent)
            ps_tree_add(a, i, -1, 0, placed);
    }
    for (int i = 0; i < a->ps.nproc; i++)
        if (!placed[i])
            ps_tree_add(a, i, -1, 0, placed);
    tui_tree_rebuild(&a->ps_tree);
}

static void tcb_pvt_usage(const app *a, uint32_t tcb_addr, unsigned *nsub,
                          uint64_t *used) {
    *nsub = 0;
    *used = 0;
    if (!a->have[3])
        return;
    for (int i = 0; i < a->info[3].nsub; i++) {
        if (a->info[3].sub[i].tcb == tcb_addr) {
            (*nsub)++;
            *used += a->info[3].sub[i].used;
        }
    }
}

static void tcb_refresh(app *a) {
    a->have_tcbs = ztcb_read(&a->tcbs);
    a->tcb_tree.count = 0;
    if (a->have_tcbs) {
        for (int i = 0; i < a->tcbs.ntcb && i < TUI_TREE_MAX; i++) {
            const ztcb *tc = &a->tcbs.tcb[i];
            tui_tree_node *nd = &a->tcb_tree.node[a->tcb_tree.count++];
            unsigned nsub = 0;
            uint64_t used = 0;
            char ub[16];

            tcb_pvt_usage(a, tc->addr, &nsub, &used);
            human(used, ub, sizeof ub);
            *nd = (tui_tree_node){
                .parent = tc->parent,
                .depth = tc->depth,
                .expanded = true,
                .style = tc->current               ? TUI_ACCENT
                         : (tc->flgs1 & 0x80u) != 0 ? TUI_BAD
                                                    : TUI_GOOD,
                .user_id = i,
            };
            (void)snprintf(nd->label, sizeof nd->label, "%08X %s%s",
                           (unsigned)tc->addr,
                           tc->prog[0] != '\0' ? tc->prog : "(system)",
                           tc->current ? " *" : "");
            if (nsub > 0)
                (void)snprintf(nd->meta, sizeof nd->meta,
                               "key=%u rb=%08X pvt=%s (%u sp)",
                               (unsigned)tc->key, (unsigned)tc->rb, ub, nsub);
            else
                (void)snprintf(nd->meta, sizeof nd->meta, "key=%u rb=%08X",
                               (unsigned)tc->key, (unsigned)tc->rb);
        }
    }
    tui_tree_rebuild(&a->tcb_tree);
}

static void draw_tcb(tui *t, app *a, tui_rect r) {
    if (!a->have_tcbs) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "TCB tree: z/OS only");
        return;
    }
    tui_viewport_clamp(&a->tcb_tree.vp, a->tcb_tree.nvis, r.h);
    tui_tree_draw(t, r, &a->tcb_tree);
}

static void draw_ps(tui *t, app *a, tui_rect r) {
    if (!a->have_ps) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", a->ps.err);
        return;
    }
    if (a->ps_tree_mode) {
        tui_viewport_clamp(&a->ps_tree.vp, a->ps_tree.nvis, r.h);
        tui_tree_draw(t, r, &a->ps_tree);
        return;
    }
    tui_table_draw(t, r, &a->pst, a->ps.nproc, ps_cell, nullptr, a);
}

static void draw_fs(tui *t, app *a, tui_rect r) {
    if (!a->have_fs) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", a->fs.err);
        return;
    }
    tui_table_draw(t, r, &a->fst, a->fs.nfs, fs_cell, nullptr, a);
}

/* ---- the console log ---- */

/* One line of the ring.  A line that arrives when the ring is full
 * overwrites the oldest, which is what a console does. */
static void log_put(app *a, const char *line, int len) {
    char *dst = a->log[a->log_next];

    if (len > LOG_COLS - 1)
        len = LOG_COLS - 1;
    if (len < 0)
        len = 0;
    (void)memcpy(dst, line, (size_t)len);
    dst[len] = '\0';
    a->log_next = (a->log_next + 1) % LOG_LINES;
    if (a->nlog < LOG_LINES)
        a->nlog++;
}

/* Line i, counted from the oldest kept. */
static const char *log_at(const app *a, int i) {
    return a->log[(a->log_next + LOG_LINES - a->nlog + i) % LOG_LINES];
}

/* The object walk lives in src/mdb.c: it parses bytes from another
 * address space and has a test of its own. */
#ifdef __MVS__
static void log_mdb_cb(const char *ts, const char *job, const char *text,
                       void *ctx) {
    app *a = ctx;
    char line[LOG_COLS];
    int n;

    if (ts != nullptr && ts[0] != '\0')
        n = snprintf(line, sizeof line, "%-8s %-8s %s", ts, job, text);
    else
        n = snprintf(line, sizeof line, "         %-8s %s", job, text);
    if (n < 0)
        return;
    if (n > (int)sizeof line - 1)
        n = (int)sizeof line - 1;
    log_put(a, line, n);
}

static void log_mdb(app *a) {
    struct zarena *z = arena_get();
    int n;

    if (z == nullptr)
        return;
    a->log_mdbs++;
    a->log_last_len = z->mdb_len;
    n = z->mdb_len < 16 ? z->mdb_len : 16;
    if (n > 0)
        (void)memcpy(a->log_mdb_head, z->mdb, (size_t)n);
    a->log_parsed += mdb_walk_ts(z->mdb, z->mdb_len, log_mdb_cb, a);
}

/* Take the console down.  Called on quit, and safe to call when it was
 * never up. */
static void log_stop(app *a) {
    struct zarena *z;

    if (!a->log_on)
        return;
    z = arena_get();
    if (z != nullptr) {
        z->creq.op = ZMCS_DEACTIVATE;
        z->creq.consid = zmcs_addr(&z->creq_consid);
        (void)zmcs(&z->creq);
    }
    a->log_on = false;
}

/* Open the console.  A refusal is not fatal: the other views do not need
 * it, so the reason is kept and shown on the tab.  All AMODE 31 request
 * data (creq, plist, name, consid, mdb) lives below 2 GB in zarena. */
static void log_start(app *a) {
    struct zarena *z;

    if (!console_opt) {
        (void)snprintf(a->log_err, sizeof a->log_err,
                       "console off: ztop -c after make auth");
        return;
    }
    z = arena_get();
    if (z == nullptr) {
        (void)snprintf(a->log_err, sizeof a->log_err,
                       "console: no storage below 2 GB");
        return;
    }
    console_name(z->creq_name);
    {
        char base[8];
        int blen = 0;

        (void)memcpy(base, z->creq_name, 8);
        while (blen < 8 && base[blen] != ' ')
            blen++;
        for (int attempt = 0; attempt < 11; attempt++) {
            z->creq = (zmcs_req){};
            (void)memcpy(z->creq_name, base, 8);
            if (attempt > 0) {
                int pos = blen < 8 ? blen : 7;
                z->creq_name[pos] = (char)('0' + (attempt - 1));
            }
            z->creq_consid = 0;
            z->creq.op = ZMCS_ACTIVATE;
            z->creq.name = zmcs_addr(z->creq_name);
            z->creq.consid = zmcs_addr(&z->creq_consid);
            (void)zmcs(&z->creq);
            if (z->creq.rc != 4)
                break; /* 0 = activated, >4 = real error; 4 = name in use */
        }
    }
    a->log_act_rc = z->creq.rc;
    a->log_act_rsn = z->creq.rsn;
    if (z->creq.rc != 0) {
        if (z->creq.rc == 12 && z->creq.rsn == 4)
            (void)snprintf(a->log_err, sizeof a->log_err,
                           "console needs APF (extattr +a on a SETUID fs)");
        else if (z->creq.rc == 12)
            (void)snprintf(a->log_err, sizeof a->log_err,
                           "MCSOPER: RACF denied %.8s (rc 12 rsn %d)",
                           z->creq_name, z->creq.rsn);
        else if (z->creq.rc == 4)
            (void)snprintf(a->log_err, sizeof a->log_err,
                           "MCSOPER: console %.8s already active (rc 4)",
                           z->creq_name);
        else
            (void)snprintf(a->log_err, sizeof a->log_err,
                           "MCSOPER activate: rc %d rsn %d", z->creq.rc,
                           z->creq.rsn);
        return;
    }
    a->log_on = true;
    a->log_consid = z->creq_consid;
    (void)snprintf(a->log_name, sizeof a->log_name, "%.8s", z->creq_name);
    a->log_err[0] = '\0';
    {
        char info[LOG_COLS];
        int n = snprintf(info, sizeof info,
                         "*        console %.8s active (CONSID %08X, HARDCOPY)",
                         z->creq_name, z->creq_consid);
        if (n > 0)
            log_put(a, info, n > (int)sizeof info - 1 ? (int)sizeof info - 1 : n);
    }
    log_poll(a);
}

/* Drain what is queued.  Bounded: a console burst must not stall a frame,
 * and one call per tick is the steady state, which costs a single
 * MCSOPMSG. */
static void log_poll(app *a) {
    struct zarena *z;
    int i;
    bool at_tail;

    if (!a->log_on)
        return;
    z = arena_get();
    if (z == nullptr)
        return;
    at_tail = a->nlog == 0 || a->log_vp.sel >= a->nlog - 1;
    /* QLIMIT bounds the queue at the console end; this bounds the work per
     * refresh, so a burst cannot stall a redraw. */
    z->creq.consid = zmcs_addr(&z->creq_consid);
    z->creq.buf = zmcs_addr(z->mdb);
    z->creq.len = zmcs_addr(&z->mdb_len);
    for (i = 0; i < 200; i++) {
        z->mdb_len = (int)sizeof z->mdb;
        z->creq.op = ZMCS_GETMSG;
        (void)zmcs(&z->creq);
        a->log_poll_rc = z->creq.rc;
        a->log_poll_rsn = z->creq.rsn;
        if (z->creq.rc == 8) /* nothing queued */
            break;
        if (z->creq.rc != 0 && z->creq.rc != 4) {
            (void)snprintf(a->log_err, sizeof a->log_err,
                           "MCSOPMSG: rc %d rsn %d", z->creq.rc, z->creq.rsn);
            log_stop(a);
            return;
        }
        log_mdb(a);
    }
    if (at_tail && a->nlog > 0)
        a->log_vp.sel = a->nlog - 1;
}

/* Issue an MVS operator command via MGCRE (SA23-1374 ch. 11) associated
 * with our active EMCS console ID so command responses route to LOG. */
static void log_cmd(app *a, const char *text) {
    struct zarena *z;
    size_t len;
    char echo[LOG_COLS];
    int n;

    if (!a->log_on) {
        (void)snprintf(a->note, sizeof a->note, "cmd: console not active");
        return;
    }
    while (*text == ' ')
        text++;
    len = strlen(text);
    while (len > 0 && text[len - 1] == ' ')
        len--;
    if (len == 0) {
        (void)snprintf(a->note, sizeof a->note, "cmd: empty command");
        return;
    }
    if (len > 126) {
        (void)snprintf(a->note, sizeof a->note, "cmd: max 126 chars");
        return;
    }
    z = arena_get();
    if (z == nullptr) {
        (void)snprintf(a->note, sizeof a->note, "cmd: no storage below 2 GB");
        return;
    }
    z->cmd_buf[0] = (unsigned char)((len >> 8) & 0xFFu);
    z->cmd_buf[1] = (unsigned char)(len & 0xFFu);
    for (size_t i = 0; i < len; i++)
        z->cmd_buf[2 + i] = (unsigned char)toupper((unsigned char)text[i]);
    z->cmd_buf[2 + len] = '\0';
    z->creq.op = ZMCS_CMD;
    z->creq.buf = zmcs_addr(z->cmd_buf);
    z->creq.consid = zmcs_addr(&z->creq_consid);
    z->creq.rc = 0;
    z->creq.rsn = 0;
    (void)zmcs(&z->creq);
    a->log_cmd_rc = z->creq.rc;
    a->log_cmd_rsn = z->creq.rsn;
    if (z->creq.rc == 12) {
        (void)snprintf(a->note, sizeof a->note,
                       "cmd: needs APF (extattr +a on a SETUID fs)");
        return;
    }
    n = snprintf(echo, sizeof echo, ">        %s", (const char *)&z->cmd_buf[2]);
    if (n > 0)
        log_put(a, echo, n > (int)sizeof echo - 1 ? (int)sizeof echo - 1 : n);
    (void)snprintf(a->note, sizeof a->note, "cmd sent: %s",
                   (const char *)&z->cmd_buf[2]);
    /* MGCRE executes asynchronously: wait briefly (up to ~500 ms) so
     * immediate command responses (e.g. D T, D JOBS,ALL) appear without
     * waiting for the next 10 s tick. */
    int before = a->nlog;
    int before_next = a->log_next;
    for (int tries = 0; tries < 10; tries++) {
        struct timeval tv = {.tv_sec = 0, .tv_usec = 50000};

        (void)select(0, nullptr, nullptr, nullptr, &tv);
        log_poll(a);
        if (a->nlog != before || a->log_next != before_next) {
            tv.tv_usec = 50000;
            (void)select(0, nullptr, nullptr, nullptr, &tv);
            log_poll(a);
            break;
        }
    }
}
#else
static void log_stop(app *a) {
    a->log_on = false;
}

static void log_start(app *a) {
    (void)snprintf(a->log_err, sizeof a->log_err, "console: z/OS only");
}

static void log_poll(app *a) {
    (void)a;
}

static void log_cmd(app *a, const char *text) {
    (void)text;
    (void)snprintf(a->note, sizeof a->note, "cmd: z/OS only");
}
#endif

static void draw_log(tui *t, app *a, tui_rect r) {
    if (!a->log_on) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s",
                   a->log_err[0] != '\0' ? a->log_err
                                         : "the console is not open");
        return;
    }
    tui_viewport_clamp(&a->log_vp, a->nlog, r.h);
    for (int i = 0; i < r.h && a->log_vp.top + i < a->nlog; i++) {
        int line = a->log_vp.top + i;

        tui_printf(t, r.x, r.y + i, r.w,
                   line == a->log_vp.sel ? TUI_TAB_ON : TUI_PLAIN, "%s",
                   log_at(a, line));
    }
}

static void kv_detail(tui *t, const app *a, tui_rect r) {
    kvrow rows[16];
    int n = build_rows(a, rows, 16);
    int i = a->kv_vp.sel;

    if (!have_sec(a)) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", sec_err(a));
        return;
    }
    if (n == 0)
        return;
    if (i >= n)
        i = n - 1;
    tui_printf(t, r.x, r.y, r.w, TUI_LABEL, "%s", rows[i].label);
    tui_printf(t, r.x, r.y + 1, r.w, rows[i].st, "%.*s", r.w, rows[i].value);
    tui_printf(t, r.x, r.y + 3, r.w, TUI_META, "%d of %d", i + 1, n);
}

static void system_detail(tui *t, const app *a, tui_rect r) {
    const zsys *z = &a->sys;
    char cvt_s[16], ecvt_s[16], smca_s[16], csd_s[16], rce_s[16], ipa_s[16];
    field f[8];
    int n = 0;

    if (!a->have_sys) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", a->sys_err);
        return;
    }
    (void)snprintf(cvt_s, sizeof cvt_s, "%08X", (unsigned)z->cvt);
    (void)snprintf(ecvt_s, sizeof ecvt_s, "%08X", (unsigned)z->ecvt);
    (void)snprintf(smca_s, sizeof smca_s, "%08X", (unsigned)z->smca);
    (void)snprintf(csd_s, sizeof csd_s, "%08X", (unsigned)z->csd);
    (void)snprintf(rce_s, sizeof rce_s, "%08X", (unsigned)z->rce);
    (void)snprintf(ipa_s, sizeof ipa_s, "%08X", (unsigned)z->ipa);
    f[n++] = (field){"cpuid", z->cpu_id[0] ? z->cpu_id : "-", TUI_ACCENT};
    f[n++] = (field){"uss os", z->os[0] ? z->os : "-", TUI_PLAIN};
    f[n++] = (field){"cvt", cvt_s, TUI_META};
    f[n++] = (field){"ecvt", ecvt_s, TUI_META};
    f[n++] = (field){"smca", smca_s, TUI_META};
    f[n++] = (field){"csd", csd_s, TUI_META};
    f[n++] = (field){"rce", rce_s, TUI_META};
    f[n++] = (field){"ipa", ipa_s, TUI_META};
    draw_fields(t, r, f, n);
}

static void job_detail(tui *t, const app *a, tui_rect r) {
    const zjob *j;
    char asid[16], ascb[16], of[32];
    field f[4];

    if (!a->have_sys || a->job_rows == 0) {
        tui_printf(t, r.x, r.y, r.w, a->have_sys ? TUI_META : TUI_BAD, "%s",
                   a->have_sys ? "no address space matches" : a->sys_err);
        return;
    }
    j = &a->sys.job[a->job_order[a->jobs.vp.sel]];
    (void)snprintf(asid, sizeof asid, "%u", j->asid);
    (void)snprintf(ascb, sizeof ascb, "%08X", (unsigned int)j->ascb);
    (void)snprintf(of, sizeof of, "%d of %d", a->jobs.vp.sel + 1, a->job_rows);
    f[0] = (field){"job", j->name, TUI_ACCENT};
    f[1] = (field){"asid", asid, TUI_PLAIN};
    f[2] = (field){"ascb", ascb, TUI_PLAIN};
    f[3] = (field){"position", of, TUI_META};
    draw_fields(t, r, f, 4);
}

static void ps_detail(tui *t, const app *a, tui_rect r) {
    const uss_proc *p = ps_selected_proc(a);
    char pid[16], ppid[16], uid[16], st[16], cpu[24];
    field f[8];

    if (p == nullptr) {
        tui_printf(t, r.x, r.y, r.w, a->have_ps ? TUI_META : TUI_BAD, "%s",
                   a->have_ps ? "no process" : a->ps.err);
        return;
    }
    (void)snprintf(pid, sizeof pid, "%d", p->pid);
    (void)snprintf(ppid, sizeof ppid, "%d", p->ppid);
    (void)snprintf(uid, sizeof uid, "%d", p->uid);
    (void)snprintf(st, sizeof st, "%c%s", p->st, p->swapped ? " swapped" : "");
    (void)snprintf(cpu, sizeof cpu, "%lu ms", p->cpu_ms);
    f[0] = (field){"command", p->cmd, TUI_ACCENT};
    f[1] = (field){"pid", pid, TUI_PLAIN};
    f[2] = (field){"parent", ppid, TUI_PLAIN};
    f[3] = (field){"uid", uid, TUI_PLAIN};
    f[4] = (field){"state", st, TUI_PLAIN};
    f[5] = (field){"cpu", cpu, TUI_PLAIN};
    f[6] = (field){"tty", p->tty[0] != '\0' ? p->tty : "-", TUI_PLAIN};
    draw_fields(t, r, f, 7);
}

static void tcb_detail(tui *t, const app *a, tui_rect r) {
    const tui_tree_node *nd = tui_tree_selected(&a->tcb_tree);
    const ztcb *tc;
    char addr_s[24], otc_s[16], rb_s[16], key_s[16], flg_s[32], pvt_s[32];
    unsigned nsub = 0;
    uint64_t used = 0;
    char ub[16];
    field f[7];

    if (!a->have_tcbs || nd == nullptr || nd->user_id < 0 ||
        nd->user_id >= a->tcbs.ntcb) {
        tui_printf(t, r.x, r.y, r.w, a->have_tcbs ? TUI_META : TUI_BAD, "%s",
                   a->have_tcbs ? "no TCB selected" : "z/OS only");
        return;
    }
    tc = &a->tcbs.tcb[nd->user_id];
    tcb_pvt_usage(a, tc->addr, &nsub, &used);
    human(used, ub, sizeof ub);
    (void)snprintf(addr_s, sizeof addr_s, "%08X%s", (unsigned)tc->addr,
                   tc->current ? " (PSATOLD)" : "");
    (void)snprintf(otc_s, sizeof otc_s, "%08X", (unsigned)tc->parent_addr);
    (void)snprintf(rb_s, sizeof rb_s, "%08X", (unsigned)tc->rb);
    (void)snprintf(key_s, sizeof key_s, "%u", (unsigned)tc->key);
    (void)snprintf(flg_s, sizeof flg_s, "%02X%s%s", (unsigned)tc->flgs1,
                   (tc->flgs1 & 0x80u) != 0 ? " ABEND" : "",
                   (tc->flgs1 & 0x20u) != 0 ? " NONDISP" : "");
    (void)snprintf(pvt_s, sizeof pvt_s, "%s (%u subpools)", ub, nsub);
    f[0] = (field){"program", tc->prog[0] ? tc->prog : "(system)", TUI_ACCENT};
    f[1] = (field){"tcb", addr_s, TUI_GOOD};
    f[2] = (field){"parent", otc_s, TUI_PLAIN};
    f[3] = (field){"active rb", rb_s, TUI_PLAIN};
    f[4] = (field){"key", key_s, TUI_PLAIN};
    f[5] = (field){"flags1", flg_s, TUI_META};
    f[6] = (field){"pvt owned", pvt_s, nsub > 0 ? TUI_ACCENT : TUI_META};
    draw_fields(t, r, f, 7);
}

static void fs_detail(tui *t, const app *a, tui_rect r) {
    const uss_fs *fs;
    char size[24], freed[24], use[16], mode[32];
    field f[7];

    if (!a->have_fs || a->fs.nfs == 0) {
        tui_printf(t, r.x, r.y, r.w, a->have_fs ? TUI_META : TUI_BAD, "%s",
                   a->have_fs ? "no file system" : a->fs.err);
        return;
    }
    fs = &a->fs.fs[a->fst.vp.sel];
    human(fs->kb_total * 1024, size, sizeof size);
    human(fs->kb_free * 1024, freed, sizeof freed);
    (void)snprintf(use, sizeof use, "%d%%", fs->pct);
    (void)snprintf(mode, sizeof mode, "%s",
                   fs->ok ? (fs->rdonly ? "read only" : "read/write")
                          : "statvfs failed");
    f[0] = (field){"mount", fs->mount, TUI_ACCENT};
    f[1] = (field){"type", fs->type, TUI_PLAIN};
    f[2] = (field){"data set", fs->fsname, TUI_PLAIN};
    f[3] = (field){"size", fs->ok ? size : "-", TUI_PLAIN};
    f[4] = (field){"free", fs->ok ? freed : "-", TUI_PLAIN};
    f[5] = (field){"used", fs->ok ? use : "-", TUI_PLAIN};
    f[6] = (field){"mode", mode, fs->ok ? TUI_PLAIN : TUI_BAD};
    draw_fields(t, r, f, 7);
}

static void log_detail(tui *t, const app *a, tui_rect r) {
    char n[48];
    int row = r.y;

    if (!a->log_on) {
        tui_printf(t, r.x, row, r.w, TUI_BAD, "%s",
                   a->log_err[0] != '\0' ? a->log_err : "closed");
        return;
    }
    if (a->nlog == 0) {
        tui_printf(t, r.x, row, r.w, TUI_META, "no messages yet");
        row += 2;
    } else {
        (void)snprintf(n, sizeof n, "%d of %d", a->log_vp.sel + 1, a->nlog);
        tui_printf(t, r.x, row, r.w, TUI_META, "%s", n);
        tui_printf(t, r.x, row + 2, r.w, TUI_PLAIN, "%s",
                   log_at(a, a->log_vp.sel));
        row += 4;
        if (a->nlog >= LOG_LINES) {
            tui_printf(t, r.x, row, r.w, TUI_META, "oldest dropped");
            row += 2;
        }
    }
    if (row + 3 < r.y + r.h) {
        tui_printf(t, r.x, row++, r.w, TUI_META,
                   "emcs %-8s id=%08X act=%d/%d", a->log_name, a->log_consid,
                   a->log_act_rc, a->log_act_rsn);
        tui_printf(t, r.x, row++, r.w, TUI_META,
                   "poll=%d/%d cmd=%d/%d mdb=%d/%d len=%d", a->log_poll_rc,
                   a->log_poll_rsn, a->log_cmd_rc, a->log_cmd_rsn, a->log_mdbs,
                   a->log_parsed, a->log_last_len);
        if (a->log_last_len > 0 && row < r.y + r.h) {
            char hx[40];
            int k = a->log_last_len < 16 ? a->log_last_len : 16;

            for (int i = 0; i < k; i++)
                (void)snprintf(hx + i * 2, 3, "%02X", a->log_mdb_head[i]);
            tui_printf(t, r.x, row++, r.w, TUI_META, "mdb=%s", hx);
        }
    }
}

static void storage_detail(tui *t, const app *a, tui_rect r) {
    if (!a->have[a->sub]) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s", sec_err(a));
        return;
    }
    if (folded(a)) {
        if (a->pvt_vp.sel < a->npvt)
            tcb_fields(t, a, r, a->pvt_vp.sel);
        return;
    }
    storage_head(t, a, r);
    if (a->sub_rows > 0 && r.h > 5)
        subpool_fields(t, a, (tui_rect){r.x, r.y + 4, r.w, r.h - 4},
                       a->sub_order[a->storage.vp.sel]);
}

/* What the four areas add up to, on the group row's detail side. */
static void overview_detail(tui *t, const app *a, tui_rect r) {
    uint64_t used = 0, freed = 0;
    int areas = 0, subs = 0;
    char u[16], f[16], a_n[8], s[8];
    field fs[4];

    for (int i = 0; i < 4; i++) {
        if (!a->have[i])
            continue;
        used += a->info[i].used;
        freed += a->info[i].free;
        subs += a->info[i].nsub;
        areas++;
    }
    human(used, u, sizeof u);
    human(freed, f, sizeof f);
    (void)snprintf(a_n, sizeof a_n, "%d of 4", areas);
    (void)snprintf(s, sizeof s, "%d", subs);
    fs[0] = (field){"areas", a_n, TUI_PLAIN};
    fs[1] = (field){"used", u, TUI_PLAIN};
    fs[2] = (field){"free", f, TUI_PLAIN};
    fs[3] = (field){"subpools", s, TUI_META};
    draw_fields(t, r, fs, 4);
}

static const tui_col sj_cols[] = {
    {"JOBNAME", 9, false},  {"JOBID", 9, false},   {"OWNER", 9, false},
    {"TYPE", 5, false},     {"CLS", 5, false},     {"PRTY", 4, true},
    {"PHASE", 9, false},    {"H", 2, false},       {"RC", 9, false},
    {"SYS", 7, false},      {"STARTED", 15, false},{"SPOOL%", 8, true},
};

static const tui_col sdd_cols[] = {
    {"DDNAME", 9, false},   {"STEP", 9, false}, {"PROC", 9, false},
    {"LINES", 8, true},     {"DATASET", 44, false},
};

static void sj_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const jes_job *j;

    if (row >= a->sj_rows) {
        buf[0] = '\0';
        return;
    }
    j = &a->jjobs.job[a->sj_order[row]];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%s", j->name);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", j->jobid);
        break;
    case 2:
        (void)snprintf(buf, len, "%s", j->owner);
        break;
    case 3:
        (void)snprintf(buf, len, "%s", j->type);
        break;
    case 4:
        (void)snprintf(buf, len, "%s", j->cls);
        break;
    case 5:
        (void)snprintf(buf, len, "%u", j->prio);
        break;
    case 6:
        (void)snprintf(buf, len, "%s", j->phase);
        break;
    case 7:
        (void)snprintf(buf, len, "%s",
                       j->dup_held ? "D" : (j->held ? "H" : ""));
        break;
    case 8:
        (void)snprintf(buf, len, "%s", j->rc);
        break;
    case 9:
        (void)snprintf(buf, len, "%s",
                       j->sys[0] != '\0' ? j->sys
                                         : (j->mem[0] != '\0' ? j->mem : "-"));
        break;
    case 10: {
        const char *ts = j->start_ts[0] != '\0' ? j->start_ts : j->input_ts;

        if (ts[0] != '\0' && strlen(ts) >= 19)
            (void)snprintf(buf, len, "%s", ts + 5); /* MM-DD HH:MM:SS */
        else
            (void)snprintf(buf, len, "%s", ts[0] != '\0' ? ts : "-");
        break;
    }
    default:
        (void)snprintf(buf, len, "%s",
                       j->spool_pct[0] != '\0' && j->spool_pct[0] != '*'
                           ? j->spool_pct
                           : "-");
        break;
    }
}

static void sdd_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const jes_dd *d;

    if (row >= a->jdds.ndd) {
        buf[0] = '\0';
        return;
    }
    d = &a->jdds.dd[row];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%s", d->ddname);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", d->stepname);
        break;
    case 2:
        (void)snprintf(buf, len, "%s", d->procstep);
        break;
    case 3:
        (void)snprintf(buf, len, "%lu", (unsigned long)d->lines);
        break;
    case 4:
        (void)snprintf(buf, len, "%s", d->dsname);
        break;
    }
}

static tui_style sj_rowstyle(void *ctx, int row) {
    const app *a = ctx;
    const jes_job *j;

    if (row < 0 || row >= a->sj_rows)
        return TUI_PLAIN;
    j = &a->jjobs.job[a->sj_order[row]];
    if (j->rc[0] == 'S' || j->rc[0] == 'U' ||
        strncmp(j->rc, "JCL", 3) == 0 || strncmp(j->rc, "CAN", 3) == 0 ||
        strncmp(j->rc, "SEC", 3) == 0 || strncmp(j->rc, "SYS", 3) == 0)
        return TUI_BAD;
    if (j->held)
        return TUI_WARN;
    if (strcmp(j->phase, "EXEC") == 0)
        return TUI_GOOD;
    return TUI_PLAIN;
}

static void draw_spool(tui *t, app *a, tui_rect r) {
    if (a->spool_lvl == 0) {
        if (!a->have_jjobs) {
            tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s",
                       a->jjobs.err[0] != '\0' ? a->jjobs.err : "no jobs");
            return;
        }
        a->sj_tbl.cols = sj_cols;
        a->sj_tbl.ncols = (int)(sizeof sj_cols / sizeof sj_cols[0]);
        tui_table_draw(t, r, &a->sj_tbl, a->sj_rows, sj_cell, sj_rowstyle, a);
        return;
    }
    if (a->spool_lvl == 1) {
        if (r.h < 2)
            return;
        tui_printf(t, r.x, r.y, r.w, TUI_ACCENT,
                   "DDs: %s  (Enter/s:Browse  Esc/Bksp:Back)", a->spool_job);
        if (!a->have_jdds) {
            tui_printf(t, r.x, r.y + 1, r.w, TUI_BAD, "%s",
                       a->jdds.err[0] != '\0' ? a->jdds.err : "no DDs");
            return;
        }
        a->sdd_tbl.cols = sdd_cols;
        a->sdd_tbl.ncols = (int)(sizeof sdd_cols / sizeof sdd_cols[0]);
        tui_table_draw(t, (tui_rect){r.x, r.y + 1, r.w, r.h - 1}, &a->sdd_tbl,
                       a->jdds.ndd, sdd_cell, nullptr, a);
        return;
    }
    if (r.h < 2)
        return;
    tui_printf(t, r.x, r.y, r.w, TUI_ACCENT, "%s  (Esc/Bksp:Back%s)",
               a->spool_dd, a->jspool.truncated ? ", truncated" : "");
    if (!a->have_jspool) {
        tui_printf(t, r.x, r.y + 1, r.w, TUI_BAD, "%s",
                   a->jspool.err[0] != '\0' ? a->jspool.err : "unreadable");
        return;
    }
    for (int i = 0; i < r.h - 1 && a->sp_vp.top + i < a->jspool.nline; i++) {
        int idx = a->sp_vp.top + i;

        tui_printf(t, r.x, r.y + 1 + i, r.w,
                   idx == a->sp_vp.sel ? TUI_TAB_ON : TUI_PLAIN, "%s",
                   a->jspool.line[idx]);
    }
}

static void spool_detail(tui *t, const app *a, tui_rect r) {
    if (a->spool_lvl == 0) {
        const jes_job *j = spool_selected_job(a);
        char cls_p[32], sys_m[24], sp_s[32];
        field f[14];
        int n = 0;

        if (j == nullptr) {
            tui_printf(t, r.x, r.y, r.w, a->have_jjobs ? TUI_META : TUI_BAD,
                       "%s", a->have_jjobs ? "no jobs" : a->jjobs.err);
            return;
        }
        (void)snprintf(cls_p, sizeof cls_p, "%s  prty %u  pos %u",
                       j->cls[0] ? j->cls : "-", j->prio, j->qpos);
        (void)snprintf(sys_m, sizeof sys_m, "%s / %s",
                       j->sys[0] ? j->sys : "-", j->mem[0] ? j->mem : "-");
        if (j->spool_tg >= 0)
            (void)snprintf(sp_s, sizeof sp_s, "%s%% (%d TGs)",
                           j->spool_pct[0] ? j->spool_pct : "-", j->spool_tg);
        else
            (void)snprintf(sp_s, sizeof sp_s, "%s",
                           j->spool_pct[0] ? j->spool_pct : "-");
        f[n++] = (field){"job", j->name, TUI_ACCENT};
        f[n++] = (field){"jobid", j->jobid, TUI_PLAIN};
        f[n++] = (field){"owner", j->owner[0] ? j->owner : "-", TUI_PLAIN};
        if (j->sub_user[0] != '\0')
            f[n++] = (field){"submitter", j->sub_user, TUI_PLAIN};
        if (j->prog_name[0] != '\0')
            f[n++] = (field){"progname", j->prog_name, TUI_META};
        f[n++] = (field){"type", j->type, TUI_PLAIN};
        f[n++] = (field){"class", cls_p, TUI_PLAIN};
        f[n++] = (field){"phase", j->phase, TUI_PLAIN};
        f[n++] = (field){"held",
                         j->dup_held ? "dup" : (j->held ? "yes" : "no"),
                         j->held ? TUI_WARN : TUI_PLAIN};
        f[n++] = (field){"rc", j->rc[0] != '\0' ? j->rc : "-", TUI_PLAIN};
        f[n++] = (field){"sys / mem", sys_m, TUI_PLAIN};
        if (j->input_ts[0] != '\0')
            f[n++] = (field){"input", j->input_ts, TUI_GOOD};
        if (j->start_ts[0] != '\0')
            f[n++] = (field){"started", j->start_ts, TUI_GOOD};
        if (j->end_ts[0] != '\0')
            f[n++] = (field){"ended", j->end_ts, TUI_META};
        if (n < 14)
            f[n++] = (field){"spool", sp_s, TUI_META};
        draw_fields(t, r, f, n);
        return;
    }
    if (a->spool_lvl == 1) {
        const jes_dd *d;
        char ln[24];
        field f[5];

        if (!a->have_jdds || a->jdds.ndd == 0) {
            tui_printf(t, r.x, r.y, r.w, a->have_jdds ? TUI_META : TUI_BAD,
                       "%s", a->have_jdds ? "no DDs" : a->jdds.err);
            return;
        }
        d = &a->jdds.dd[a->sdd_tbl.vp.sel];
        (void)snprintf(ln, sizeof ln, "%lu", (unsigned long)d->lines);
        f[0] = (field){"ddname", d->ddname, TUI_ACCENT};
        f[1] = (field){"step", d->stepname[0] ? d->stepname : "-", TUI_PLAIN};
        f[2] = (field){"proc", d->procstep[0] ? d->procstep : "-", TUI_PLAIN};
        f[3] = (field){"lines", ln, TUI_PLAIN};
        f[4] = (field){"dataset", d->dsname, TUI_META};
        draw_fields(t, r, f, 5);
        return;
    }
    tui_printf(t, r.x, r.y, r.w, TUI_META, "line %d of %d",
               a->jspool.nline > 0 ? a->sp_vp.sel + 1 : 0, a->jspool.nline);
    if (a->jspool.nline > 0)
        tui_printf(t, r.x, r.y + 2, r.w, TUI_PLAIN, "%s",
                   a->jspool.line[a->sp_vp.sel]);
}

static const tui_col ss_cols[] = {
    {"NAME", 6, false},   {"STATUS", 10, false}, {"TYPE", 9, false},
    {"SSVT", 10, false},  {"SSCT", 10, false},
};

static const char *subsys_status(const zsubsys *s) {
    if ((s->flg1 & 0x10u) != 0)
        return "DELETED";
    return s->ssvt != 0 ? "ACTIVE" : "INACTIVE";
}

static const char *subsys_type(const zsubsys *s) {
    if (s->primary)
        return "PRIMARY";
    if (s->ssid == 2)
        return "JES2";
    if (s->ssid == 3)
        return "JES3";
    return s->sscx != 0 ? "DYNAMIC" : "STATIC";
}

static void ss_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const zsubsys *s;

    if (row >= a->ss_rows) {
        buf[0] = '\0';
        return;
    }
    s = &a->subsys.sub[a->ss_order[row]];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%s", s->name);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", subsys_status(s));
        break;
    case 2:
        (void)snprintf(buf, len, "%s", subsys_type(s));
        break;
    case 3:
        (void)snprintf(buf, len, "%08X", (unsigned)s->ssvt);
        break;
    default:
        (void)snprintf(buf, len, "%08X", (unsigned)s->ssct);
        break;
    }
}

static tui_style ss_rowstyle(void *ctx, int row) {
    const app *a = ctx;
    const zsubsys *s;

    if (row < 0 || row >= a->ss_rows)
        return TUI_PLAIN;
    s = &a->subsys.sub[a->ss_order[row]];
    if ((s->flg1 & 0x10u) != 0)
        return TUI_BAD;
    if (s->primary)
        return TUI_ACCENT;
    return s->ssvt != 0 ? TUI_GOOD : TUI_META;
}

static void draw_subsys(tui *t, app *a, tui_rect r) {
    if (!a->have_subsys) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "subsystems: z/OS only");
        return;
    }
    a->ss_tbl.cols = ss_cols;
    a->ss_tbl.ncols = (int)(sizeof ss_cols / sizeof ss_cols[0]);
    tui_table_draw(t, r, &a->ss_tbl, a->ss_rows, ss_cell, ss_rowstyle, a);
}

static void subsys_detail(tui *t, const app *a, tui_rect r) {
    const zsubsys *s;
    char ssct_s[16], ssvt_s[16], sscx_s[16], flags_s[32];
    field f[7];

    if (!a->have_subsys || a->ss_rows == 0 || a->ss_tbl.vp.sel < 0 ||
        a->ss_tbl.vp.sel >= a->ss_rows) {
        tui_printf(t, r.x, r.y, r.w, a->have_subsys ? TUI_META : TUI_BAD, "%s",
                   a->have_subsys ? "no subsystems" : "z/OS only");
        return;
    }
    s = &a->subsys.sub[a->ss_order[a->ss_tbl.vp.sel]];
    (void)snprintf(ssct_s, sizeof ssct_s, "%08X", (unsigned)s->ssct);
    (void)snprintf(ssvt_s, sizeof ssvt_s, "%08X", (unsigned)s->ssvt);
    (void)snprintf(sscx_s, sizeof sscx_s, "%08X", (unsigned)s->sscx);
    (void)snprintf(flags_s, sizeof flags_s, "%02X%s%s", (unsigned)s->flg1,
                   (s->flg1 & 0x40u) != 0 ? " UPSS" : "",
                   (s->flg1 & 0x20u) != 0 ? " INTRDR" : "");
    f[0] = (field){"name", s->name, TUI_ACCENT};
    f[1] = (field){"status", subsys_status(s),
                   s->ssvt != 0 ? TUI_GOOD : TUI_META};
    f[2] = (field){"type", subsys_type(s), TUI_PLAIN};
    f[3] = (field){"ssct", ssct_s, TUI_PLAIN};
    f[4] = (field){"ssvt", ssvt_s, TUI_PLAIN};
    f[5] = (field){"sscx", sscx_s, TUI_PLAIN};
    f[6] = (field){"flags", flags_s, TUI_META};
    draw_fields(t, r, f, 7);
}

static const tui_col apf_cols[] = {
    {"#", 4, true},
    {"VOLUME", 8, false},
    {"DATASET", 46, false},
};

static void apf_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    int idx;

    if (row >= a->apf_rows) {
        buf[0] = '\0';
        return;
    }
    idx = a->apf_order[row];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%d", idx + 1);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", a->apf.entry[idx].vol);
        break;
    default:
        (void)snprintf(buf, len, "%s", a->apf.entry[idx].dsn);
        break;
    }
}

static tui_style apf_rowstyle(void *ctx, int row) {
    const app *a = ctx;

    if (row < 0 || row >= a->apf_rows)
        return TUI_PLAIN;
    return a->apf.entry[a->apf_order[row]].sms ? TUI_ACCENT : TUI_PLAIN;
}

static void draw_apf(tui *t, app *a, tui_rect r) {
    if (!a->have_apf) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "%s",
                   a->apf_err[0] != '\0' ? a->apf_err : "apf: unavailable");
        return;
    }
    a->apf_tbl.cols = apf_cols;
    a->apf_tbl.ncols = (int)(sizeof apf_cols / sizeof apf_cols[0]);
    tui_table_draw(t, r, &a->apf_tbl, a->apf_rows, apf_cell, apf_rowstyle, a);
}

static void apf_detail(tui *t, const app *a, tui_rect r) {
    const zapf_entry *e;
    char seq[16];
    field f[4];

    if (!a->have_apf || a->apf_rows == 0 || a->apf_tbl.vp.sel < 0 ||
        a->apf_tbl.vp.sel >= a->apf_rows) {
        tui_printf(t, r.x, r.y, r.w, a->have_apf ? TUI_META : TUI_BAD, "%s",
                   a->have_apf ? "no APF entries" : a->apf_err);
        return;
    }
    e = &a->apf.entry[a->apf_order[a->apf_tbl.vp.sel]];
    (void)snprintf(seq, sizeof seq, "%d of %d",
                   a->apf_order[a->apf_tbl.vp.sel] + 1, a->apf.nentry);
    f[0] = (field){"dataset", e->dsn, TUI_ACCENT};
    f[1] = (field){"volume", e->vol, e->sms ? TUI_GOOD : TUI_PLAIN};
    f[2] = (field){"sms", e->sms ? "yes" : "no", TUI_PLAIN};
    f[3] = (field){"entry", seq, TUI_META};
    draw_fields(t, r, f, 4);
}

static const tui_col lnk_cols[] = {
    {"#", 4, true},
    {"DATASET", 48, false},
};

static void lnk_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    int idx;

    if (row >= a->lnk_rows) {
        buf[0] = '\0';
        return;
    }
    idx = a->lnk_order[row];
    if (col == 0)
        (void)snprintf(buf, len, "%d", idx + 1);
    else
        (void)snprintf(buf, len, "%s", a->lnklst.dsn[idx]);
}

static void draw_lnklst(tui *t, app *a, tui_rect r) {
    if (!a->have_lnklst) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "linklist: z/OS only");
        return;
    }
    a->lnk_tbl.cols = lnk_cols;
    a->lnk_tbl.ncols = (int)(sizeof lnk_cols / sizeof lnk_cols[0]);
    tui_table_draw(t, r, &a->lnk_tbl, a->lnk_rows, lnk_cell, nullptr, a);
}

static void lnklst_detail(tui *t, const app *a, tui_rect r) {
    char seq[16];
    field f[2];

    if (!a->have_lnklst || a->lnk_rows == 0 || a->lnk_tbl.vp.sel < 0 ||
        a->lnk_tbl.vp.sel >= a->lnk_rows) {
        tui_printf(t, r.x, r.y, r.w, a->have_lnklst ? TUI_META : TUI_BAD, "%s",
                   a->have_lnklst ? "no LNKLST datasets" : "z/OS only");
        return;
    }
    (void)snprintf(seq, sizeof seq, "%d of %d",
                   a->lnk_order[a->lnk_tbl.vp.sel] + 1, a->lnklst.ndsn);
    f[0] = (field){"dataset", a->lnklst.dsn[a->lnk_order[a->lnk_tbl.vp.sel]],
                   TUI_ACCENT};
    f[1] = (field){"order", seq, TUI_META};
    draw_fields(t, r, f, 2);
}

static const tui_col sym_cols[] = {
    {"SYMBOL", 20, false},
    {"VALUE", 44, false},
};

static void sym_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const zsym *s;

    if (row >= a->sym_rows) {
        buf[0] = '\0';
        return;
    }
    s = &a->syms.sym[a->sym_order[row]];
    if (col == 0)
        (void)snprintf(buf, len, "%s", s->name);
    else
        (void)snprintf(buf, len, "%s", s->value);
}

static void draw_syms(tui *t, app *a, tui_rect r) {
    if (!a->have_syms) {
        tui_printf(t, r.x, r.y, r.w, TUI_BAD, "symbols: z/OS only");
        return;
    }
    a->sym_tbl.cols = sym_cols;
    a->sym_tbl.ncols = (int)(sizeof sym_cols / sizeof sym_cols[0]);
    tui_table_draw(t, r, &a->sym_tbl, a->sym_rows, sym_cell, nullptr, a);
}

static void sym_detail(tui *t, const app *a, tui_rect r) {
    const zsym *s;
    field f[2];

    if (!a->have_syms || a->sym_rows == 0 || a->sym_tbl.vp.sel < 0 ||
        a->sym_tbl.vp.sel >= a->sym_rows) {
        tui_printf(t, r.x, r.y, r.w, a->have_syms ? TUI_META : TUI_BAD, "%s",
                   a->have_syms ? "no symbols" : "z/OS only");
        return;
    }
    s = &a->syms.sym[a->sym_order[a->sym_tbl.vp.sel]];
    f[0] = (field){"symbol", s->name, TUI_ACCENT};
    f[1] = (field){"value", s->value, TUI_GOOD};
    draw_fields(t, r, f, 2);
}

static const tui_col user_cols[] = {
    {"USER", 10, false},    {"TYPE", 5, false},  {"ASID/PID", 10, true},
    {"LINE", 12, false},    {"FROM", 22, false}, {"SINCE", 10, false},
};

static void user_since_str(long sec, char *buf, size_t len) {
    if (sec <= 0) {
        (void)snprintf(buf, len, "-");
        return;
    }
    time_t tt = (time_t)sec;
    struct tm tm;

    if (localtime_r(&tt, &tm) == nullptr) {
        (void)snprintf(buf, len, "-");
        return;
    }
    (void)strftime(buf, len, "%H:%M:%S", &tm);
}

static void user_cell(void *ctx, int row, int col, char *buf, size_t len) {
    const app *a = ctx;
    const online_user *u;

    if (row >= a->user_rows) {
        buf[0] = '\0';
        return;
    }
    u = &a->users[a->user_order[row]];
    switch (col) {
    case 0:
        (void)snprintf(buf, len, "%s", u->user);
        break;
    case 1:
        (void)snprintf(buf, len, "%s", u->type);
        break;
    case 2:
        if (strcmp(u->type, "TSO") == 0)
            (void)snprintf(buf, len, "AS%u", u->asid);
        else
            (void)snprintf(buf, len, "%d", u->pid);
        break;
    case 3:
        (void)snprintf(buf, len, "%s", u->line);
        break;
    case 4:
        (void)snprintf(buf, len, "%s", u->host);
        break;
    default:
        user_since_str(u->login_sec, buf, len);
        break;
    }
}

static tui_style user_rowstyle(void *ctx, int row) {
    const app *a = ctx;

    if (row < 0 || row >= a->user_rows)
        return TUI_PLAIN;
    return strcmp(a->users[a->user_order[row]].type, "TSO") == 0 ? TUI_ACCENT
                                                                 : TUI_GOOD;
}

static void draw_users(tui *t, app *a, tui_rect r) {
    a->user_tbl.cols = user_cols;
    a->user_tbl.ncols = (int)(sizeof user_cols / sizeof user_cols[0]);
    tui_table_draw(t, r, &a->user_tbl, a->user_rows, user_cell, user_rowstyle,
                   a);
}

static void user_detail(tui *t, const app *a, tui_rect r) {
    const online_user *u;
    char id_s[24], since[16], ascb_s[16], tsb_s[16];
    field f[7];
    int n = 0;

    if (a->user_rows == 0 || a->user_tbl.vp.sel < 0 ||
        a->user_tbl.vp.sel >= a->user_rows) {
        tui_printf(t, r.x, r.y, r.w, TUI_META, "no online users");
        return;
    }
    u = &a->users[a->user_order[a->user_tbl.vp.sel]];
    f[n++] = (field){"user", u->user, TUI_ACCENT};
    f[n++] = (field){"type", u->type,
                     strcmp(u->type, "TSO") == 0 ? TUI_ACCENT : TUI_GOOD};
    if (strcmp(u->type, "TSO") == 0) {
        (void)snprintf(id_s, sizeof id_s, "%u (0x%04X)", u->asid, u->asid);
        (void)snprintf(ascb_s, sizeof ascb_s, "%08X", (unsigned)u->ascb);
        (void)snprintf(tsb_s, sizeof tsb_s, "%08X", (unsigned)u->tsb);
        f[n++] = (field){"asid", id_s, TUI_PLAIN};
        f[n++] = (field){"ascb", ascb_s, TUI_META};
        f[n++] = (field){"tsb", tsb_s, TUI_META};
    } else {
        (void)snprintf(id_s, sizeof id_s, "%d", u->pid);
        user_since_str(u->login_sec, since, sizeof since);
        f[n++] = (field){"pid", id_s, TUI_PLAIN};
        f[n++] = (field){"line", u->line, TUI_PLAIN};
        f[n++] = (field){"from", u->host, TUI_PLAIN};
        f[n++] = (field){"since", since, TUI_META};
    }
    draw_fields(t, r, f, n);
}

/* ---- Line Commands modal & Detail modal for all large object panels ---- */

typedef struct linecmd_item {
    char key;
    const char *name;
    const char *desc;
} linecmd_item;

static bool panel_has_linecmds(const app *a) {
    switch (a->sec) {
    case SEC_JOBS:
    case SEC_USERS:
    case SEC_SUBSYS:
    case SEC_APF:
    case SEC_LNKLST:
    case SEC_SYM:
    case SEC_PS:
    case SEC_FS:
    case SEC_TCB:
        return true;
    case SEC_SPOOL:
        return a->spool_lvl < 2;
    default:
        return false;
    }
}

static int linecmd_list(const app *a, linecmd_item *out, int max) {
    int n = 0;

    if (a->sec == SEC_SPOOL && a->spool_lvl == 0) {
        if (n < max) out[n++] = (linecmd_item){'s', "Spool DDs", "Browse job spool datasets"};
        if (n < max) out[n++] = (linecmd_item){'?', "DDs Modal", "Open spool DDs in popup"};
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full job properties modal"};
        if (n < max) out[n++] = (linecmd_item){'h', "Hold", "Hold job in JES2 (SSI 85)"};
        if (n < max) out[n++] = (linecmd_item){'a', "Release", "Release held job (SSI 85)"};
        if (n < max) out[n++] = (linecmd_item){'c', "Cancel", "Cancel job (SSI 85)"};
        if (n < max) out[n++] = (linecmd_item){'p', "Purge", "Purge job and output (SSI 85)"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D J,<name> on console"};
    } else if (a->sec == SEC_SPOOL && a->spool_lvl == 1) {
        if (n < max) out[n++] = (linecmd_item){'s', "Read Spool", "Open spool dataset text"};
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full DD properties modal"};
    } else if (a->sec == SEC_JOBS) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full address space detail modal"};
        if (n < max) out[n++] = (linecmd_item){'j', "Spool DDs", "Open matching JES2 spool DDs"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D A,<name> on console"};
        if (n < max) out[n++] = (linecmd_item){'c', "Cancel", "Issue MVS C <name> via console"};
    } else if (a->sec == SEC_USERS) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full online user session modal"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D TS,<user> on console"};
        if (n < max) out[n++] = (linecmd_item){'c', "Cancel/Term", "Cancel TSO user or SIGTERM USS"};
    } else if (a->sec == SEC_SUBSYS) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full SSCT/SSVT detail modal"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display All", "Issue MVS D SSI,ALL,SUB=<name>"};
        if (n < max) out[n++] = (linecmd_item){'l', "Display List", "Issue MVS D SSI,LIST,SUB=<name>"};
    } else if (a->sec == SEC_APF) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full APF library & LNKLST check"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D PROG,APF,DSNAME=..."};
    } else if (a->sec == SEC_LNKLST) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full LNKLST & APF status check"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D PROG,LNKLST"};
    } else if (a->sec == SEC_SYM) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full system symbol value modal"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D SYMBOLS"};
    } else if (a->sec == SEC_PS) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full process detail modal"};
        if (n < max) out[n++] = (linecmd_item){'k', "SIGTERM", "Send SIGTERM (graceful stop)"};
        if (n < max) out[n++] = (linecmd_item){'K', "SIGKILL", "Send SIGKILL (force kill)"};
    } else if (a->sec == SEC_FS) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full filesystem detail modal"};
        if (n < max) out[n++] = (linecmd_item){'i', "Display", "Issue MVS D OMVS,F,N=<fsname>"};
    } else if (a->sec == SEC_TCB) {
        if (n < max) out[n++] = (linecmd_item){'d', "Detail", "Full TCB & PVT storage modal"};
        if (n < max) out[n++] = (linecmd_item){'e', "Expand All", "Expand all TCB branches"};
        if (n < max) out[n++] = (linecmd_item){'E', "Collapse All", "Collapse all TCB branches"};
    }
    return n;
}

static void selected_item_label(const app *a, char *buf, size_t len) {
    buf[0] = '\0';
    if (a->sec == SEC_SPOOL && a->spool_lvl == 0) {
        const jes_job *j = spool_selected_job(a);

        if (j != nullptr)
            (void)snprintf(buf, len, "%s (%s)", j->name, j->jobid);
    } else if (a->sec == SEC_SPOOL && a->spool_lvl == 1 && a->have_jdds &&
               a->sdd_tbl.vp.sel < a->jdds.ndd) {
        (void)snprintf(buf, len, "%s", a->jdds.dd[a->sdd_tbl.vp.sel].ddname);
    } else if (a->sec == SEC_JOBS && a->job_rows > 0 &&
               a->jobs.vp.sel < a->job_rows) {
        const zjob *j = &a->sys.job[a->job_order[a->jobs.vp.sel]];

        (void)snprintf(buf, len, "%s (ASID %u)", j->name, j->asid);
    } else if (a->sec == SEC_USERS && a->user_rows > 0 &&
               a->user_tbl.vp.sel < a->user_rows) {
        const online_user *u = &a->users[a->user_order[a->user_tbl.vp.sel]];

        (void)snprintf(buf, len, "%s (%s)", u->user, u->type);
    } else if (a->sec == SEC_SUBSYS && a->ss_rows > 0 &&
               a->ss_tbl.vp.sel < a->ss_rows) {
        (void)snprintf(buf, len, "%s",
                       a->subsys.sub[a->ss_order[a->ss_tbl.vp.sel]].name);
    } else if (a->sec == SEC_APF && a->apf_rows > 0 &&
               a->apf_tbl.vp.sel < a->apf_rows) {
        (void)snprintf(buf, len, "%s",
                       a->apf.entry[a->apf_order[a->apf_tbl.vp.sel]].dsn);
    } else if (a->sec == SEC_LNKLST && a->lnk_rows > 0 &&
               a->lnk_tbl.vp.sel < a->lnk_rows) {
        (void)snprintf(buf, len, "%s",
                       a->lnklst.dsn[a->lnk_order[a->lnk_tbl.vp.sel]]);
    } else if (a->sec == SEC_SYM && a->sym_rows > 0 &&
               a->sym_tbl.vp.sel < a->sym_rows) {
        (void)snprintf(buf, len, "%s",
                       a->syms.sym[a->sym_order[a->sym_tbl.vp.sel]].name);
    } else if (a->sec == SEC_PS) {
        const uss_proc *p = ps_selected_proc(a);

        if (p != nullptr)
            (void)snprintf(buf, len, "PID %d", p->pid);
    } else if (a->sec == SEC_FS && a->fs.nfs > 0 &&
               a->fst.vp.sel < a->fs.nfs) {
        (void)snprintf(buf, len, "%s", a->fs.fs[a->fst.vp.sel].mount);
    } else if (a->sec == SEC_TCB) {
        const tui_tree_node *nd = tui_tree_selected(&a->tcb_tree);

        if (nd != nullptr)
            (void)snprintf(buf, len, "%s", nd->label);
    }
}

static void console_display_cmd(app *a, const char *mvs) {
    if (!a->log_on)
        log_start(a);
    if (!a->log_on) {
        (void)snprintf(a->note, sizeof a->note, "%s",
                       a->log_err[0] != '\0' ? a->log_err
                                             : "console not active");
        return;
    }
    log_cmd(a, mvs);
    set_sec(a, SEC_LOG);
    a->pane = 1;
    if (a->nlog > 0)
        a->log_vp.sel = a->nlog - 1;
}

static void open_linecmd_modal(app *a) {
    if (!panel_has_linecmds(a) || vrows(a) == 0)
        return;
    a->detail_modal = false;
    a->linecmd = true;
    a->lcmd_sel = 0;
}

static void exec_linecmd(app *a, char key) {
    char mvs[96];

    a->linecmd = false;
    if (key == 'd' || key == 'D') {
        if (vrows(a) > 0) {
            if (a->sec == SEC_APF && !a->have_lnklst)
                lnklst_refresh(a);
            if (a->sec == SEC_LNKLST && !a->have_apf)
                apf_refresh(a);
            a->detail_modal = true;
        }
        return;
    }
    if (a->sec == SEC_SPOOL && a->spool_lvl == 0) {
        const jes_job *j = spool_selected_job(a);

        if (key == 's' || key == 'S')
            spool_open_dds(a);
        else if (key == '?')
            spool_open_dds_modal(a);
        else if (key == 'h' || key == 'H')
            spool_ask_mod(a, CFM_JOB_HOLD, "hold");
        else if (key == 'a' || key == 'A')
            spool_ask_mod(a, CFM_JOB_REL, "release");
        else if (key == 'c' || key == 'C')
            spool_ask_mod(a, CFM_JOB_CAN, "cancel");
        else if (key == 'p' || key == 'P')
            spool_ask_mod(a, CFM_JOB_PURGE, "purge");
        else if ((key == 'i' || key == 'I') && j != nullptr) {
            (void)snprintf(mvs, sizeof mvs, "D J,%s", j->name);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_SPOOL && a->spool_lvl == 1) {
        if (key == 's' || key == 'S')
            spool_open_file(a);
    } else if (a->sec == SEC_JOBS) {
        if (key == 'j' || key == 'J' || key == 's' || key == 'S')
            job_open_spool_modal(a);
        else if (key == 'c' || key == 'C')
            job_ask_cancel(a);
        else if ((key == 'i' || key == 'I') && a->job_rows > 0 &&
                 a->jobs.vp.sel < a->job_rows) {
            (void)snprintf(mvs, sizeof mvs, "D A,%s",
                           a->sys.job[a->job_order[a->jobs.vp.sel]].name);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_USERS) {
        if (key == 'c' || key == 'C' || key == 'k')
            user_ask_action(a);
        else if ((key == 'i' || key == 'I') && a->user_rows > 0 &&
                 a->user_tbl.vp.sel < a->user_rows) {
            const online_user *u =
                &a->users[a->user_order[a->user_tbl.vp.sel]];

            if (strcmp(u->type, "TSO") == 0)
                (void)snprintf(mvs, sizeof mvs, "D TS,%s", u->user);
            else
                (void)snprintf(mvs, sizeof mvs, "D OMVS,U=%s", u->user);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_SUBSYS) {
        if ((key == 'i' || key == 'I') && a->ss_rows > 0 &&
            a->ss_tbl.vp.sel < a->ss_rows) {
            (void)snprintf(mvs, sizeof mvs, "D SSI,ALL,SUB=%s",
                           a->subsys.sub[a->ss_order[a->ss_tbl.vp.sel]].name);
            console_display_cmd(a, mvs);
        } else if ((key == 'l' || key == 'L') && a->ss_rows > 0 &&
                   a->ss_tbl.vp.sel < a->ss_rows) {
            (void)snprintf(mvs, sizeof mvs, "D SSI,LIST,SUB=%s",
                           a->subsys.sub[a->ss_order[a->ss_tbl.vp.sel]].name);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_APF) {
        if ((key == 'i' || key == 'I') && a->apf_rows > 0 &&
            a->apf_tbl.vp.sel < a->apf_rows) {
            (void)snprintf(
                mvs, sizeof mvs, "D PROG,APF,DSNAME=%s",
                a->apf.entry[a->apf_order[a->apf_tbl.vp.sel]].dsn);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_LNKLST) {
        if (key == 'i' || key == 'I')
            console_display_cmd(a, "D PROG,LNKLST");
    } else if (a->sec == SEC_SYM) {
        if (key == 'i' || key == 'I')
            console_display_cmd(a, "D SYMBOLS");
    } else if (a->sec == SEC_PS) {
        if (key == 'k')
            ps_ask_kill(a, SIGTERM);
        else if (key == 'K')
            ps_ask_kill(a, SIGKILL);
    } else if (a->sec == SEC_FS) {
        if ((key == 'i' || key == 'I') && a->fs.nfs > 0 &&
            a->fst.vp.sel < a->fs.nfs) {
            (void)snprintf(mvs, sizeof mvs, "D OMVS,F,N=%s",
                           a->fs.fs[a->fst.vp.sel].fsname);
            console_display_cmd(a, mvs);
        }
    } else if (a->sec == SEC_TCB) {
        if (key == 'e' || key == 'E')
            (void)tui_tree_key(&a->tcb_tree, key, 20);
    }
}

/* Default action on s, Enter, or double-click on a row. */
static void panel_default_action(app *a, int w, int h) {
    if (a->sec == SEC_STORAGE) {
        if (a->pane == 0)
            a->sto_open = !a->sto_open;
        else
            set_sec(a, a->kv_vp.sel < 4 ? a->kv_vp.sel : SEC_CSA);
        return;
    }
    if (a->sec <= SEC_PVT && vrows(a) > 0) {
        if (panes_of(w, h).side)
            a->pane = 1;
        else {
            a->popup = true;
            a->tcb_popup = folded(a);
        }
        return;
    }
    if (a->sec == SEC_SPOOL) {
        if (a->spool_lvl == 0)
            spool_open_dds(a);
        else if (a->spool_lvl == 1)
            spool_open_file(a);
        return;
    }
    if (panel_has_linecmds(a) && vrows(a) > 0) {
        exec_linecmd(a, 'd');
        return;
    }
    if (a->pane == 0)
        a->pane = 1;
}

static void draw_linecmd_modal(tui *t, const app *a) {
    linecmd_item items[12];
    int n = linecmd_list(a, items, 12);
    char label[64], title[96];
    tui_rect body;

    if (n == 0)
        return;
    selected_item_label(a, label, sizeof label);
    if (label[0] != '\0')
        (void)snprintf(title, sizeof title, "LINE COMMANDS: %s", label);
    else
        (void)snprintf(title, sizeof title, "LINE COMMANDS: %s",
                       sec_names[a->sec]);
    body = tui_modal_open(t, 64, n + 4, title,
                          "Key/Enter=run  j/k=move  ESC/q=cancel");
    if (body.w <= 0 || body.h <= 0)
        return;
    for (int i = 0; i < n && i < body.h; i++) {
        bool on = i == a->lcmd_sel;
        int y = body.y + i;

        if (on)
            tui_fill(t, body.x, y, body.w, 1, ' ', TUI_TAB_ON);
        tui_printf(t, body.x + 1, y, 3, on ? TUI_TAB_ON : TUI_KEYCAP, " %c ",
                   items[i].key);
        tui_printf(t, body.x + 5, y, 13, on ? TUI_TAB_ON : TUI_ACCENT, "%-12s",
                   items[i].name);
        tui_printf(t, body.x + 19, y, body.w - 20, on ? TUI_TAB_ON : TUI_PLAIN,
                   "%s", items[i].desc);
    }
}

static void draw_detail_modal(tui *t, const app *a) {
    char label[64], title[96];
    tui_rect body;

    selected_item_label(a, label, sizeof label);
    if (label[0] != '\0')
        (void)snprintf(title, sizeof title, "%s DETAIL: %s", sec_names[a->sec],
                       label);
    else
        (void)snprintf(title, sizeof title, "%s DETAIL", sec_names[a->sec]);
    body = tui_modal_open(t, t->w - 10 > 74 ? 74 : t->w - 6, 19, title,
                          "x=line cmds  ESC/Enter/q=close");
    if (body.w <= 0 || body.h <= 0)
        return;
    if (a->sec == SEC_APF && a->apf_rows > 0 &&
        a->apf_tbl.vp.sel < a->apf_rows) {
        const zapf_entry *e = &a->apf.entry[a->apf_order[a->apf_tbl.vp.sel]];
        bool in_lnk = false;
        char seq[24];
        field f[5];

        if (a->have_lnklst) {
            for (int i = 0; i < a->lnklst.ndsn; i++)
                if (strcmp(a->lnklst.dsn[i], e->dsn) == 0) {
                    in_lnk = true;
                    break;
                }
        }
        (void)snprintf(seq, sizeof seq, "%d of %d",
                       a->apf_order[a->apf_tbl.vp.sel] + 1, a->apf.nentry);
        f[0] = (field){"dataset", e->dsn, TUI_ACCENT};
        f[1] = (field){"volume", e->vol, e->sms ? TUI_GOOD : TUI_PLAIN};
        f[2] = (field){"sms", e->sms ? "yes (SMS managed)" : "no", TUI_PLAIN};
        f[3] = (field){"lnklst",
                       a->have_lnklst ? (in_lnk ? "yes (in active LNKLST)" : "no")
                                      : "n/a",
                       in_lnk ? TUI_GOOD : TUI_META};
        f[4] = (field){"entry", seq, TUI_META};
        draw_fields(t, body, f, 5);
        return;
    }
    if (a->sec == SEC_LNKLST && a->lnk_rows > 0 &&
        a->lnk_tbl.vp.sel < a->lnk_rows) {
        const char *dsn = a->lnklst.dsn[a->lnk_order[a->lnk_tbl.vp.sel]];
        const zapf_entry *ae = nullptr;
        char seq[24], apfs[32];
        field f[3];

        if (a->have_apf) {
            for (int i = 0; i < a->apf.nentry; i++)
                if (strcmp(a->apf.entry[i].dsn, dsn) == 0) {
                    ae = &a->apf.entry[i];
                    break;
                }
        }
        (void)snprintf(seq, sizeof seq, "%d of %d",
                       a->lnk_order[a->lnk_tbl.vp.sel] + 1, a->lnklst.ndsn);
        if (ae != nullptr)
            (void)snprintf(apfs, sizeof apfs, "yes (%s)", ae->vol);
        else
            (void)snprintf(apfs, sizeof apfs, "%s",
                           a->have_apf ? "no" : "n/a");
        f[0] = (field){"dataset", dsn, TUI_ACCENT};
        f[1] = (field){"order", seq, TUI_PLAIN};
        f[2] = (field){"apf", apfs, ae != nullptr ? TUI_GOOD : TUI_META};
        draw_fields(t, body, f, 3);
        return;
    }
    if (a->sec == SEC_JOBS)
        job_detail(t, a, body);
    else if (a->sec == SEC_SPOOL)
        spool_detail(t, a, body);
    else if (a->sec == SEC_USERS)
        user_detail(t, a, body);
    else if (a->sec == SEC_SUBSYS)
        subsys_detail(t, a, body);
    else if (a->sec == SEC_SYM)
        sym_detail(t, a, body);
    else if (a->sec == SEC_PS)
        ps_detail(t, a, body);
    else if (a->sec == SEC_FS)
        fs_detail(t, a, body);
    else if (a->sec == SEC_TCB)
        tcb_detail(t, a, body);
}

static void detail_pane(tui *t, const app *a, tui_rect r) {
    if (a->sec == SEC_STORAGE)
        overview_detail(t, a, r);
    else if (a->sec <= SEC_PVT)
        storage_detail(t, a, r);
    else if (a->sec == SEC_SYSTEM)
        system_detail(t, a, r);
    else if (a->sec == SEC_PAGING)
        kv_detail(t, a, r);
    else if (a->sec == SEC_JOBS)
        job_detail(t, a, r);
    else if (a->sec == SEC_PS)
        ps_detail(t, a, r);
    else if (a->sec == SEC_FS)
        fs_detail(t, a, r);
    else if (a->sec == SEC_SPOOL)
        spool_detail(t, a, r);
    else if (a->sec == SEC_SUBSYS)
        subsys_detail(t, a, r);
    else if (a->sec == SEC_APF)
        apf_detail(t, a, r);
    else if (a->sec == SEC_LNKLST)
        lnklst_detail(t, a, r);
    else if (a->sec == SEC_SYM)
        sym_detail(t, a, r);
    else if (a->sec == SEC_USERS)
        user_detail(t, a, r);
    else if (a->sec == SEC_TCB)
        tcb_detail(t, a, r);
    else
        log_detail(t, a, r);
}

/* ---- the panes ---- */

/* The group's own list: the four areas, one row each, so opening STORAGE
 * says what it holds before you descend into a subpool list. */
static void draw_overview(tui *t, app *a, tui_rect r) {
    for (int i = 0; i < 4 && i < r.h; i++) {
        const vsm_info *v = &a->info[i];
        char used[16] = "-", freed[16] = "-", use[8] = "-";
        bool on = a->kv_vp.sel == i && a->pane == 1;

        if (a->have[i]) {
            human(v->used, used, sizeof used);
            human(v->free, freed, sizeof freed);
            (void)snprintf(use, sizeof use, "%d%%", pct(v));
        }
        tui_printf(t, r.x, r.y + i, r.w, on ? TUI_TAB_ON : TUI_PLAIN,
                   "%-6s %9s %9s %4s", sec_names[i], used, freed, use);
    }
}

/* One-line inline action bar at the top of the middle pane so every panel
 * advertises its exact keys right where the user is looking. */
static const char *panel_action_bar(const app *a) {
    switch (a->sec) {
    case SEC_JOBS:
        return "Keys: [Enter/s]Detail  [x]Line Cmds  [i]Display  [c]Cancel  [o/O]Sort  [/]Filter";
    case SEC_SPOOL:
        if (a->spool_lvl == 0)
            return "Keys: [Enter/s]DDs  [x]Line Cmds  [h]Hold  [a]Rel  [c]Can  [p]Purge  [/]Filter";
        return nullptr; /* lvl 1 & 2 draw their own job/DD header bar */
    case SEC_USERS:
        return "Keys: [Enter/s]Detail  [x]Line Cmds  [i]Display  [c]Cancel  [/]Filter  [r]Refresh";
    case SEC_PS:
        return a->ps_tree_mode
                   ? "Keys: [Enter/s]Detail  [T]Flat  [Space/e/E]Tree  [x]Line Cmds  [K]TERM  [X]KILL"
                   : "Keys: [Enter/s]Detail  [T]Tree  [x]Line Cmds  [K]SIGTERM  [X]SIGKILL  [r]Refresh";
    case SEC_TCB:
        return "Keys: [Enter/s]Detail  [Space/Left/Right]Branch  [e/E]Exp/Col  [x]Line Cmds  [r]Refresh";
    case SEC_FS:
        return "Keys: [Enter/s]Detail  [x]Line Cmds  [i]D OMVS  [r]Refresh  [?]Help";
    case SEC_LOG:
        return "Keys: [/]Issue MVS cmd  [j/k/G]Scroll  [r]Poll  [?]Help";
    case SEC_SUBSYS:
    case SEC_APF:
    case SEC_LNKLST:
    case SEC_SYM:
        return "Keys: [Enter/s]Detail  [x]Line Cmds  [i]MVS Display  [/]Filter  [r]Refresh";
    case SEC_PVT:
        return "Keys: [s/S]Sort  [/]Filter  [t]Fold TCBs  [T]TCB Tree  [Enter]Detail  [?]Help";
    case SEC_CSA:
    case SEC_SQA:
    case SEC_LSQA:
        return "Keys: [s/S]Sort  [/]Filter  [Enter]Detail  [?]Help";
    default:
        return "Keys: [1-9]Panel  [TAB]Pane  [:]Cmd  [r]Refresh  [P]Pause  [?]Help";
    }
}

static void draw_middle(tui *t, app *a, tui_rect r) {
    const char *bar = panel_action_bar(a);

    if (bar != nullptr && r.h >= 2) {
        tui_action_bar(t, r.x, r.y, r.w, bar);
        r.y++;
        r.h--;
    }
    if (a->sec == SEC_STORAGE)
        draw_overview(t, a, r);
    else if (a->sec <= SEC_PVT)
        draw_storage(t, a, r);
    else if (a->sec == SEC_JOBS)
        draw_jobs(t, a, r);
    else if (a->sec == SEC_PS)
        draw_ps(t, a, r);
    else if (a->sec == SEC_FS)
        draw_fs(t, a, r);
    else if (a->sec == SEC_LOG)
        draw_log(t, a, r);
    else if (a->sec == SEC_SPOOL)
        draw_spool(t, a, r);
    else if (a->sec == SEC_SUBSYS)
        draw_subsys(t, a, r);
    else if (a->sec == SEC_APF)
        draw_apf(t, a, r);
    else if (a->sec == SEC_LNKLST)
        draw_lnklst(t, a, r);
    else if (a->sec == SEC_SYM)
        draw_syms(t, a, r);
    else if (a->sec == SEC_USERS)
        draw_users(t, a, r);
    else if (a->sec == SEC_TCB)
        draw_tcb(t, a, r);
    else if (a->sec == SEC_SYSTEM)
        draw_system_dashboard(t, a, r);
    else
        draw_rows(t, a, r);
}

/* STORAGE is a group its four areas fold under; the rest sit flat,
 * because they are objects rather than areas.  One row table, so the
 * highlight, the keys and the mouse all walk the same list. */
typedef struct secrow {
    const char *name;
    int sec; /**< SEC_COUNT for nothing; the group is SEC_STORAGE */
    int depth;
    int num;  /* the menu number: 1..9 for a top-level row */
    char sub; /* 'a'.. under that number, 0 when the row is top level */
} secrow;

/* A row's code comes from where it sits, not from the section: storage is
 * 1, its four areas are 1a..1d, and the flat sections follow with 2..9.
 * The key handler walks this same list, so a code on screen is a code that
 * moves. */
static int sec_rows(const app *a, secrow *rows, int max) {
    static const char *const flat[] = {
        "system",       "addr spaces", "jobs",       "console",
        "online users", "subsystems",  "apf list",   "linklist",
        "symbols",      "tcb tree",    "processes",  "file systems",
        "paging",
    };
    static const int flat_sec[] = {
        SEC_SYSTEM, SEC_JOBS,   SEC_SPOOL,  SEC_LOG,
        SEC_USERS,  SEC_SUBSYS, SEC_APF,    SEC_LNKLST,
        SEC_SYM,    SEC_TCB,    SEC_PS,     SEC_FS,
        SEC_PAGING,
    };
    int n = 0, top = 0;

    if (n < max)
        rows[n++] = (secrow){"storage", SEC_STORAGE, 0, ++top, 0};
    if (a->sto_open)
        for (int i = 0; i < 4 && n < max; i++)
            rows[n++] = (secrow){sec_names[i], i, 1, top, (char)('a' + i)};
    for (int i = 0; i < (int)(sizeof flat / sizeof flat[0]) && n < max; i++)
        rows[n++] = (secrow){flat[i], flat_sec[i], 0, ++top, 0};
    return n;
}

static int sec_index(const app *a) {
    secrow rows[SEC_COUNT + 1];
    int n = sec_rows(a, rows, SEC_COUNT + 1);

    for (int i = 0; i < n; i++)
        if (rows[i].sec == a->sec)
            return i;
    return 0;
}

/* Up and down walk the rows on screen, not the sections, so a folded group
 * costs one key press instead of four. */
static void sec_step(app *a, int d) {
    secrow rows[SEC_COUNT + 1];
    int n = sec_rows(a, rows, SEC_COUNT + 1);
    int i = (sec_index(a) + d + n) % n;

    set_sec(a, rows[i].sec);
}

static void draw_sections(tui *t, app *a, tui_rect r) {
    secrow rows[SEC_COUNT + 1];
    int n = sec_rows(a, rows, SEC_COUNT + 1);

    a->sec_vp.sel = sec_index(a);
    tui_viewport_clamp(&a->sec_vp, n, r.h);
    for (int i = a->sec_vp.top; i < n && i < a->sec_vp.top + r.h; i++) {
        bool cur = a->sec == rows[i].sec;
        bool on = cur && a->pane == 0;
        tui_style st_code = on ? TUI_TAB_ON : (cur ? TUI_ACCENT : TUI_META);
        tui_style st_name =
            on ? TUI_TAB_ON
               : (cur ? TUI_TAB_ON
                      : (rows[i].sec == SEC_STORAGE ? TUI_ACCENT : TUI_PLAIN));
        int y = r.y + (i - a->sec_vp.top);
        int x = r.x + rows[i].depth * 2 + 3;
        int w = r.w - rows[i].depth * 2 - 3;
        char code[8];

        if (rows[i].sub != 0)
            (void)snprintf(code, sizeof code, "%d%c", rows[i].num, rows[i].sub);
        else if (rows[i].num <= 9)
            (void)snprintf(code, sizeof code, "%d", rows[i].num);
        else
            (void)snprintf(code, sizeof code, "-");
        if (cur)
            tui_fill(t, r.x, y, r.w, 1, ' ', on ? TUI_TAB_ON : TUI_BAR);
        tui_printf(t, r.x + rows[i].depth * 2, y, 3, st_code, "%s", code);
        if (rows[i].sec == SEC_STORAGE)
            tui_printf(t, x, y, w, st_name, "%s %s",
                       a->sto_open ? "-" : "+", rows[i].name);
        else
            tui_printf(t, x, y, w, st_name, "%s", rows[i].name);
    }
}

static void box(tui *t, tui_rect r, const char *title, bool on) {
    tui_box_frame(t, r.x, r.y, r.w, r.h, on ? TUI_ACCENT : TUI_FRAME, title,
                  on ? TUI_ACCENT : TUI_LABEL);
}

/* The status bar's right side: where the cursor is.  The detail pane
 * carries the rest, so this stays one line. */
static void status_right(const app *a, char *buf, size_t len) {
    if (a->paused)
        (void)snprintf(buf, len, "PAUSED");
    else if (a->pane == 0)
        (void)snprintf(buf, len, "sections");
    else
        (void)snprintf(buf, len, "%s %d", sec_names[a->sec], vrows(a));
}

static void draw_spool_modal(tui *t, app *a) {
    char title[96];
    tui_rect body;

    if (a->spool_modal == 1) {
        (void)snprintf(title, sizeof title, "SPOOL DDs: %s", a->spool_job);
        body = tui_modal_open(t, t->w - 6, t->h - 4, title,
                              "Enter/s=read  j/k=move  ESC/q=close");
        if (body.w <= 0 || body.h <= 0)
            return;
        if (!a->have_jdds || a->jdds.ndd == 0) {
            tui_printf(t, body.x, body.y, body.w, TUI_BAD, "%s",
                       a->jdds.err[0] != '\0' ? a->jdds.err
                                              : "no spool DDs for this job");
            return;
        }
        tui_viewport_clamp(&a->sdd_tbl.vp, a->jdds.ndd,
                           body.h > 1 ? body.h - 1 : 1);
        a->sdd_tbl.cols = sdd_cols;
        a->sdd_tbl.ncols = (int)(sizeof sdd_cols / sizeof sdd_cols[0]);
        tui_table_draw(t, body, &a->sdd_tbl, a->jdds.ndd, sdd_cell, nullptr, a);
        return;
    }
    (void)snprintf(title, sizeof title, "%s%s", a->spool_dd,
                   a->jspool.truncated ? " [truncated]" : "");
    body = tui_modal_open(t, t->w - 4, t->h - 4, title,
                          "j/k/PgUp/PgDn=scroll  h/l=pan  ESC=DDs  q=close");
    if (body.w <= 0 || body.h <= 0)
        return;
    if (!a->have_jspool) {
        tui_printf(t, body.x, body.y, body.w, TUI_BAD, "%s",
                   a->jspool.err[0] != '\0' ? a->jspool.err : "unreadable");
        return;
    }
    if (a->jspool.nline == 0) {
        tui_printf(t, body.x, body.y, body.w, TUI_META, "(empty spool file)");
        return;
    }
    tui_viewport_clamp(&a->sp_vp, a->jspool.nline, body.h);
    for (int i = 0; i < body.h && a->sp_vp.top + i < a->jspool.nline; i++) {
        int idx = a->sp_vp.top + i;
        const char *ln = a->jspool.line[idx];
        size_t l = strlen(ln);
        const char *slice = (size_t)a->spool_col < l ? ln + a->spool_col : "";

        tui_printf(t, body.x, body.y + i, body.w,
                   idx == a->sp_vp.sel ? TUI_TAB_ON : TUI_PLAIN, "%s", slice);
    }
}

static void view(void *model, tui *t) {
    app *a = model;
    panes p = panes_of(t->w, t->h);
    tui_rect body;
    char right_text[48];

    tui_clear(t);
    draw_header(t, a);
    if (t->w < 60 || t->h < 16) {
        tui_printf(t, 1, 3, 0, TUI_BAD, "terminal too small: need 60x16");
        tui_statusbar(t, nullptr, "");
        return;
    }
    body = pane_body(p.mid);
    int mh = body.h > 1 ? body.h - 1 : 1;

    /* Every selection is clamped before the detail pane reads it. */
    tui_viewport_clamp(&a->storage.vp, a->info[a->sub].nsub, mh);
    tui_viewport_clamp(&a->pvt_vp, a->npvt, mh);
    tui_viewport_clamp(&a->jobs.vp, a->job_rows, mh);
    tui_viewport_clamp(&a->pst.vp, a->ps.nproc, mh);
    tui_viewport_clamp(&a->fst.vp, a->fs.nfs, mh);
    tui_viewport_clamp(&a->log_vp, a->nlog, mh);
    tui_viewport_clamp(&a->sj_tbl.vp, a->sj_rows, mh);
    tui_viewport_clamp(&a->sdd_tbl.vp, a->jdds.ndd, mh);
    tui_viewport_clamp(&a->sp_vp, a->jspool.nline, mh);
    tui_viewport_clamp(&a->ss_tbl.vp, a->ss_rows, mh);
    tui_viewport_clamp(&a->apf_tbl.vp, a->apf_rows, mh);
    tui_viewport_clamp(&a->lnk_tbl.vp, a->lnk_rows, mh);
    tui_viewport_clamp(&a->sym_tbl.vp, a->sym_rows, mh);
    tui_viewport_clamp(&a->user_tbl.vp, a->user_rows, mh);
    tui_viewport_clamp(&a->kv_vp, vrows(a), mh);

    box(t, p.left, "SECTIONS", a->pane == 0);
    draw_sections(t, a, pane_body(p.left));
    box(t, p.mid, sec_names[a->sec], a->pane == 1);
    draw_middle(t, a, body);
    if (p.side) {
        box(t, p.right, "DETAIL", false);
        detail_pane(t, a, pane_body(p.right));
    }
    if (a->popup)
        draw_popup(t, a);
    if (a->detail_modal)
        draw_detail_modal(t, a);
    if (a->linecmd)
        draw_linecmd_modal(t, a);
    if (a->spool_modal > 0)
        draw_spool_modal(t, a);
    if (a->help)
        draw_help(t, a);
    status_right(a, right_text, sizeof right_text);
    if (a->confirming) {
        tui_fill(t, 0, t->h - 2, t->w, 1, ' ', TUI_BAR);
        tui_printf(t, 1, t->h - 2, t->w - 2, TUI_WARN, "%s", a->confirm_msg);
    } else if (a->linecmd) {
        tui_fill(t, 0, t->h - 2, t->w, 1, ' ', TUI_BAR);
        tui_printf(t, 1, t->h - 2, t->w - 2, TUI_ACCENT,
                   "Line commands: press key or j/k + Enter  (ESC cancels)");
    } else if (a->commanding) {
        draw_cmd_hint(t, a);
    } else if (a->filtering) {
        tui_put(t, 0, t->h - 2, "/", 1, TUI_KEYCAP);
        tui_input_draw(t, (tui_rect){1, t->h - 2, t->w - 1, 1}, &a->fin,
                       TUI_BAR);
    } else {
        int n = (int)strlen(right_text);

        tui_fill(t, 0, t->h - 2, t->w, 1, ' ', TUI_BAR);
        if (a->note[0] != '\0')
            tui_printf(t, 1, t->h - 2, t->w - 21, TUI_WARN, "%s", a->note);
        else
            tui_keymap_footer(t, 0, t->h - 2, t->w - 20, keymap, KEYMAP_COUNT,
                              a->sec);
        if (n > 0)
            tui_printf(t, t->w - 1 - n, t->h - 2, n, TUI_PLAIN, "%s",
                       right_text);
    }
    /* The command line stays on the last row whether it has focus or not. */
    tui_fill(t, 0, t->h - 1, t->w, 1, ' ', TUI_BAR);
    tui_put(t, 0, t->h - 1, ":", 1, TUI_KEYCAP);
    tui_input_draw(t, (tui_rect){1, t->h - 1, t->w - 1, 1}, &a->cin, TUI_BAR);
    /* A unique match is shown greyed after the cursor when typing the command
     * word itself (never past the end of first->name or over the cursor). */
    if (a->commanding && a->cin.pos == a->cin.len && a->cin.len > 0) {
        size_t plen = strcspn(a->cin.buf, " ");

        if (a->cin.buf[plen] == '\0') {
            const command *first;
            size_t common;
            int count;

            first = command_prefix(a->cin.buf, plen, &common, &count);
            if (count == 1 && plen < strlen(first->name))
                tui_printf(t, 3 + a->cin.len, t->h - 1,
                           t->w - 3 - a->cin.len, TUI_META, "%s",
                           first->name + plen);
        }
    }
}

static bool parse_areas(const char *s, unsigned int *mask) {
    unsigned int m = 0;

    while (*s != '\0') {
        size_t n = strcspn(s, ",");

        if (n == 3 && strncmp(s, "csa", 3) == 0)
            m |= 1u << 0;
        else if (n == 3 && strncmp(s, "sqa", 3) == 0)
            m |= 1u << 1;
        else if (n == 4 && strncmp(s, "lsqa", 4) == 0)
            m |= 1u << 2;
        else if (n == 3 && strncmp(s, "pvt", 3) == 0)
            m |= 1u << 3;
        else if (n == 3 && strncmp(s, "all", 3) == 0)
            m |= 0xFu;
        else
            return false;
        s += n;
        if (*s == ',')
            s++;
    }
    *mask = m;
    return m != 0;
}

static void usage(FILE *f) {
    (void)fprintf(
        f,
        "usage: ztop [-a csa|sqa|lsqa|pvt|all] [-s] [-j] [-p] [-x] [-d "
        "[seconds]]\n"
        "  -a  storage areas to report (default csa); comma-separate or all\n"
        "  -s  system name, host, release, IPL and address-space count\n"
        "  -j  one line per address space\n"
        "  -p  auxiliary storage: page data sets, local paging, VIO journal\n"
        "  -x  dump the VSMLIST work and data areas (one-shot only)\n"
        "  -d  force the interactive view (the default on a terminal)\n"
        "  -c  accepted for compatibility (console is on by default when APF)\n"
        "  -h  this text\n");
}

static int64_t now_ms(void) {
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wheel(app *a, int dir, int height) {
    tui_viewport_move(vp_of(a), dir, vrows(a), height);
}

/** @brief A section, an object, double-click, right-click, the wheel. */
static bool mouse_event(tui_app *ui, const tui_msg *m) {
    app *a = ui->model;
    const tui_mouse *mo = &m->mouse;
    panes p = panes_of(m->w, m->h);
    tui_rect body;
    int row;

    if (mo->button == 64 || mo->button == 65) {
        int dir = mo->button == 64 ? -1 : 1;

        if (tui_rect_hit(p.mid, mo->x, mo->y)) {
            a->pane = 1;
            wheel(a, dir, pane_body(p.mid).h);
        } else if (tui_rect_hit(p.left, mo->x, mo->y)) {
            secrow rows[SEC_COUNT + 1];
            int n = sec_rows(a, rows, SEC_COUNT + 1);

            tui_viewport_move(&a->sec_vp, dir, n, pane_body(p.left).h);
            if (a->sec_vp.sel < n)
                set_sec(a, rows[a->sec_vp.sel].sec);
        }
        return true;
    }
    if (mo->release || (mo->button != 0 && mo->button != 2))
        return false;
    if (mo->y == m->h - 1 && mo->button == 0) {
        a->filtering = false;
        a->commanding = true;
        a->cin.focus = true;
        return true;
    }
    /* A click on the panes takes the keys back from the command line. */
    a->commanding = false;
    a->cin.focus = false;
    if (mo->button == 0 && tui_rect_hit(p.left, mo->x, mo->y)) {
        secrow rows[SEC_COUNT + 1];
        int n = sec_rows(a, rows, SEC_COUNT + 1);
        int i = a->sec_vp.top + (mo->y - pane_body(p.left).y);

        if (i < 0 || i >= n)
            return false;
        a->pane = 0;
        a->last_click_ms = 0;
        set_sec(a, rows[i].sec);
        return true;
    }
    if (!tui_rect_hit(p.mid, mo->x, mo->y))
        return false;
    a->pane = 1;
    body = pane_body(p.mid);
    /* Account for the 1-row inline action bar plus the table header row. */
    row = panel_action_bar(a) != nullptr ? 1 : 0;
    if (a->sec <= SEC_PVT || a->sec == SEC_JOBS ||
        (a->sec == SEC_PS && !a->ps_tree_mode) ||
        a->sec == SEC_FS || a->sec == SEC_SUBSYS || a->sec == SEC_APF ||
        a->sec == SEC_LNKLST || a->sec == SEC_SYM || a->sec == SEC_USERS ||
        (a->sec == SEC_SPOOL && a->spool_lvl < 2))
        row++;
    if (a->sec == SEC_SPOOL && a->spool_lvl > 0)
        row++;
    if (mo->y < body.y + row)
        return true;
    row = vp_of(a)->top + (mo->y - body.y - row);
    if (row < 0 || row >= vrows(a))
        return true;
    vp_of(a)->sel = row;
    if (mo->button == 2) {
        open_linecmd_modal(a);
        return true;
    }
    /* Double-click on the same row within 450 ms runs the default action. */
    {
        int64_t tnow = now_ms();

        if (a->last_click_ms > 0 && tnow - a->last_click_ms <= 450 &&
            a->last_click_sec == a->sec &&
            a->last_click_lvl == a->spool_lvl && a->last_click_row == row) {
            a->last_click_ms = 0;
            panel_default_action(a, m->w, m->h);
        } else {
            a->last_click_ms = tnow;
            a->last_click_sec = a->sec;
            a->last_click_lvl = a->spool_lvl;
            a->last_click_row = row;
        }
    }
    return true;
}

static bool update(tui_app *ui, const tui_msg *m) {
    app *a = ui->model;
    int height;

    if (a->help) {
        if (m->type == TUI_MSG_KEY &&
            (m->key == '?' || m->key == 'H' || m->key == TUI_KEY_ESC ||
             m->key == 'q' || m->key == 0x03))
            a->help = false;
        return true;
    }
    if (a->popup) {
        if (m->type == TUI_MSG_KEY) {
            a->popup = false;
            a->tcb_popup = false;
        }
        return true;
    }
    if (a->detail_modal) {
        if (m->type == TUI_MSG_TICK) {
            if (!a->paused)
                log_poll(a);
            return true;
        }
        if (m->type == TUI_MSG_RESIZE)
            return true;
        if (m->type == TUI_MSG_KEY) {
            if (m->key == 'x') {
                open_linecmd_modal(a);
                return true;
            }
            if (m->key == TUI_KEY_ESC || m->key == 'q' || m->key == '\r' ||
                m->key == '\n' || m->key == 0x03)
                a->detail_modal = false;
            return true;
        }
        if (m->type == TUI_MSG_MOUSE && !m->mouse.release &&
            m->mouse.button == 0) {
            a->detail_modal = false;
            return true;
        }
        return false;
    }
    if (a->linecmd) {
        linecmd_item items[12];
        int n = linecmd_list(a, items, 12);

        if (m->type == TUI_MSG_TICK) {
            if (!a->paused)
                log_poll(a);
            return true;
        }
        if (m->type == TUI_MSG_RESIZE)
            return true;
        if (m->type == TUI_MSG_KEY) {
            if (m->key == TUI_KEY_ESC || m->key == 'q' || m->key == 0x03) {
                a->linecmd = false;
                return true;
            }
            if (m->key == TUI_KEY_UP || m->key == 'k') {
                if (n > 0)
                    a->lcmd_sel = (a->lcmd_sel - 1 + n) % n;
                return true;
            }
            if (m->key == TUI_KEY_DOWN || m->key == 'j') {
                if (n > 0)
                    a->lcmd_sel = (a->lcmd_sel + 1) % n;
                return true;
            }
            if ((m->key == '\r' || m->key == '\n') && n > 0 &&
                a->lcmd_sel >= 0 && a->lcmd_sel < n) {
                exec_linecmd(a, items[a->lcmd_sel].key);
                return true;
            }
            for (int i = 0; i < n; i++) {
                if (m->key == (unsigned char)items[i].key) {
                    exec_linecmd(a, items[i].key);
                    return true;
                }
            }
            return true;
        }
        return false;
    }
    if (a->spool_modal > 0) {
        int mh = m->h > 8 ? m->h - 6 : 4;

        if (m->type == TUI_MSG_TICK) {
            if (!a->paused)
                log_poll(a);
            return true;
        }
        if (m->type == TUI_MSG_RESIZE)
            return true;
        if (m->type == TUI_MSG_MOUSE) {
            int dir = m->mouse.button == 64 ? -3 : (m->mouse.button == 65 ? 3 : 0);

            if (dir != 0) {
                if (a->spool_modal == 1)
                    tui_viewport_move(&a->sdd_tbl.vp, dir, a->jdds.ndd,
                                      mh > 1 ? mh - 1 : 1);
                else
                    tui_viewport_move(&a->sp_vp, dir, a->jspool.nline, mh);
                return true;
            }
            if (a->spool_modal == 1 && !m->mouse.release &&
                m->mouse.button == 0) {
                int top_y = 4; /* modal border + table header */
                int r = a->sdd_tbl.vp.top + (m->mouse.y - top_y);

                if (r >= 0 && r < a->jdds.ndd) {
                    int64_t tnow = now_ms();

                    a->sdd_tbl.vp.sel = r;
                    if (a->last_click_ms > 0 && tnow - a->last_click_ms <= 450 &&
                        a->last_click_sec == -99 && a->last_click_row == r) {
                        a->last_click_ms = 0;
                        if (spool_load_file(a))
                            a->spool_modal = 2;
                    } else {
                        a->last_click_ms = tnow;
                        a->last_click_sec = -99;
                        a->last_click_row = r;
                    }
                    return true;
                }
            }
            return false;
        }
        if (m->type != TUI_MSG_KEY)
            return false;
        if (a->spool_modal == 1) {
            if (m->key == TUI_KEY_ESC || m->key == TUI_KEY_DEL ||
                m->key == 'q' || m->key == 0x03) {
                a->spool_modal = 0;
                return true;
            }
            if (m->key == '\r' || m->key == '\n' || m->key == 's' ||
                m->key == 'S') {
                if (spool_load_file(a))
                    a->spool_modal = 2;
                return true;
            }
            return tui_viewport_key(&a->sdd_tbl.vp, m->key, a->jdds.ndd,
                                    mh > 1 ? mh - 1 : 1);
        }
        if (m->key == 'q' || m->key == 0x03) {
            a->spool_modal = 0;
            return true;
        }
        if (m->key == TUI_KEY_ESC || m->key == TUI_KEY_DEL) {
            a->spool_modal = 1;
            return true;
        }
        if (m->key == 'h' || m->key == TUI_KEY_LEFT) {
            a->spool_col = a->spool_col >= 8 ? a->spool_col - 8 : 0;
            return true;
        }
        if (m->key == 'l' || m->key == TUI_KEY_RIGHT) {
            if (a->spool_col + 8 < JES_SPOOL_COLS)
                a->spool_col += 8;
            return true;
        }
        if (m->key == '0') {
            a->spool_col = 0;
            return true;
        }
        return tui_viewport_key(&a->sp_vp, m->key, a->jspool.nline, mh);
    }
    if (m->type == TUI_MSG_TICK) {
        if (!a->paused)
            collect(a);
        return true;
    }
    if (m->type == TUI_MSG_RESIZE)
        return true;
    if (m->type == TUI_MSG_MOUSE)
        return mouse_event(ui, m);
    if (m->type != TUI_MSG_KEY)
        return false;
    a->note[0] = '\0'; /* the last command's answer lasts one key */

    if (a->confirming) {
        if (m->key == 'y' || m->key == 'Y')
            confirm_exec(a);
        else {
            a->confirming = false;
            a->confirm_kind = CFM_NONE;
            (void)snprintf(a->note, sizeof a->note, "cancelled");
        }
        return true;
    }

    if (a->filtering || a->commanding) {
        tui_input *in = a->filtering ? &a->fin : &a->cin;

        if (m->key == TUI_KEY_ESC || m->key == 0x03) {
            if (a->filtering) {
                a->fin = (tui_input){};
                filter_changed(a);
            }
            a->cin = (tui_input){};
            a->filtering = false;
            a->commanding = false;
        } else if (m->key == '\r' || m->key == '\n') {
            if (a->commanding) {
                run_command(a, a->cin.buf);
                a->cin.focus = false; /* the text stays, the keys come back */
            } else {
                a->fin = (tui_input){};
            }
            a->filtering = false;
            a->commanding = false;
        } else if (a->commanding && m->key == TUI_KEY_TAB) {
            complete_command(a);
        } else {
            (void)tui_input_key(in, m->key);
            if (a->filtering)
                filter_changed(a);
        }
        return true;
    }

    if (m->key == '/' || m->key == ':') {
        if (m->key == '/' && a->sec == SEC_LOG) {
            a->commanding = true;
            a->cin = (tui_input){};
            a->cin.buf[0] = '/';
            a->cin.len = 1;
            a->cin.pos = 1;
            a->cin.focus = true;
            return true;
        }
        tui_input *in = m->key == '/' ? &a->fin : &a->cin;

        if (m->key == '/')
            a->filtering = true;
        else
            a->commanding = true;
        *in = (tui_input){};
        in->focus = true;
        return true;
    }
    if (m->key == 'x' && panel_has_linecmds(a)) {
        open_linecmd_modal(a);
        return true;
    }
    if (m->key == 's' && panel_has_linecmds(a)) {
        panel_default_action(a, m->w, m->h);
        return true;
    }
    if (m->key == 'i' && panel_has_linecmds(a) && a->sec != SEC_PS) {
        exec_linecmd(a, 'i');
        return true;
    }
    if (m->key == 'K' && a->sec == SEC_PS) {
        ps_ask_kill(a, SIGTERM);
        return true;
    }
    if (m->key == 'X' && a->sec == SEC_PS) {
        ps_ask_kill(a, SIGKILL);
        return true;
    }
    /* Direct SDSF-style row keys on JOBS (SEC_SPOOL), ADDR SPACES, USERS. */
    if (a->sec == SEC_SPOOL && a->spool_lvl == 0) {
        if (m->key == 'h') {
            spool_ask_mod(a, CFM_JOB_HOLD, "hold");
            return true;
        }
        if (m->key == 'a') {
            spool_ask_mod(a, CFM_JOB_REL, "release");
            return true;
        }
        if (m->key == 'c') {
            spool_ask_mod(a, CFM_JOB_CAN, "cancel");
            return true;
        }
        if (m->key == 'p') {
            spool_ask_mod(a, CFM_JOB_PURGE, "purge");
            return true;
        }
    }
    if (a->sec == SEC_JOBS && m->key == 'c') {
        job_ask_cancel(a);
        return true;
    }
    if (a->sec == SEC_USERS && m->key == 'c') {
        user_ask_action(a);
        return true;
    }
    if ((m->key == TUI_KEY_ESC || m->key == TUI_KEY_BS ||
         m->key == TUI_KEY_DEL || m->key == '\b') &&
        a->sec == SEC_SPOOL && a->spool_lvl > 0) {
        a->spool_lvl--;
        return true;
    }

    if (m->key == 'q' || m->key == TUI_KEY_ESC || m->key == 0x03) {
        log_stop(a);
        ui->quit = true;
        return false;
    }
    if (m->key == '?') {
        if (a->sec == SEC_SPOOL && a->spool_lvl == 0)
            spool_open_dds_modal(a);
        else
            a->help = true;
        return true;
    }
    if (m->key == 'H') {
        a->help = true;
        return true;
    }
    if (m->key == 'P') {
        a->paused = !a->paused;
        return true;
    }
    if (m->key == 't' && a->sec == SEC_PVT) {
        a->pvt_fold = !a->pvt_fold;
        return true;
    }
    if (m->key == 'T' && a->sec == SEC_PVT) {
        set_sec(a, SEC_TCB);
        a->pane = 1;
        return true;
    }
    if (m->key == 'T' && a->sec == SEC_PS) {
        a->ps_tree_mode = !a->ps_tree_mode;
        if (a->ps_tree_mode)
            build_ps_tree(a);
        return true;
    }
    if (m->key == 'r') {
        collect(a);
        if (a->sec == SEC_JOBS || (a->sec == SEC_SPOOL && a->spool_lvl == 0))
            spool_refresh_jobs(a);
        if (a->sec == SEC_SUBSYS)
            subsys_refresh(a);
        if (a->sec == SEC_APF)
            apf_refresh(a);
        if (a->sec == SEC_LNKLST)
            lnklst_refresh(a);
        if (a->sec == SEC_SYM)
            syms_refresh(a);
        if (a->sec == SEC_USERS)
            users_refresh(a);
        if (a->sec == SEC_TCB)
            tcb_refresh(a);
        return true;
    }
    if (m->key == '+' || m->key == '=') {
        if (a->interval < 60)
            a->interval++;
        a->tapp->tick_ms = a->interval * 1000;
        return true;
    }
    if (m->key == '-' && a->interval > 1) {
        a->interval--;
        a->tapp->tick_ms = a->interval * 1000;
        return true;
    }
    /* Pane and section keys.  TAB switches panes, a digit names a section,
     * [ ] walk the list, and the arrow keys move between the two panes. */
    if (m->key == TUI_KEY_TAB || m->key == TUI_KEY_BACKTAB) {
        a->pane = !a->pane;
        return true;
    }
    if (a->pane == 1 && (m->key == TUI_KEY_LEFT || m->key == TUI_KEY_RIGHT)) {
        int th = pane_body(panes_of(m->w, m->h).mid).h;

        if (a->sec == SEC_TCB && tui_tree_key(&a->tcb_tree, m->key, th))
            return true;
        if (a->sec == SEC_PS && a->ps_tree_mode &&
            tui_tree_key(&a->ps_tree, m->key, th))
            return true;
    }
    if (m->key == TUI_KEY_RIGHT) {
        if (a->pane == 0 && a->sec == SEC_STORAGE)
            a->sto_open = true;
        a->pane = 1;
        return true;
    }
    if (m->key == TUI_KEY_LEFT) {
        if (a->pane == 0 && a->sec == SEC_STORAGE && a->sto_open)
            a->sto_open = false;
        else if (a->pane == 0 && a->sec <= SEC_PVT)
            set_sec(a, SEC_STORAGE);
        else
            a->pane = 0;
        return true;
    }
    /* A menu code picks its row: a digit the top level (and moves focus into
     * its table), a letter one of the open storage group's areas (1a..1d)
     * when STORAGE is open and focused so a..d never hijack row actions on
     * other panels. */
    if ((m->key >= '1' && m->key <= '9') ||
        (m->key >= 'a' && m->key <= 'd' && a->sto_open &&
         (a->pane == 0 || a->sec == SEC_STORAGE || a->sec <= SEC_PVT))) {
        secrow rows[SEC_COUNT + 1];
        int n = sec_rows(a, rows, SEC_COUNT + 1);

        for (int i = 0; i < n; i++) {
            bool digit = m->key >= '1' && m->key <= '9';
            bool hit = digit ? rows[i].sub == 0 && rows[i].num == m->key - '0'
                             : rows[i].sub == (char)m->key;

            if (hit) {
                if (rows[i].sec == SEC_STORAGE && a->sec == SEC_STORAGE)
                    a->sto_open = !a->sto_open;
                a->spool_lvl = 0;
                set_sec(a, rows[i].sec);
                a->sec_vp.sel = i;
                if (rows[i].sec != SEC_STORAGE)
                    a->pane = 1;
                return true;
            }
        }
        return false;
    }
    if (m->key == '[' || m->key == ']') {
        sec_step(a, m->key == ']' ? 1 : -1);
        return true;
    }
    if (a->pane == 0 && (m->key == TUI_KEY_UP || m->key == TUI_KEY_DOWN)) {
        sec_step(a, m->key == TUI_KEY_DOWN ? 1 : -1);
        return true;
    }
    if ((m->key == 's' || m->key == 'S') && a->sec <= SEC_PVT) {
        if (m->key == 's')
            a->sub_sort = (a->sub_sort + 1) % SS_COUNT;
        else
            a->sub_dir = -a->sub_dir;
        return true;
    }
    if ((m->key == 'o' || m->key == 'O') && a->sec == SEC_JOBS) {
        if (m->key == 'o')
            a->job_sort = (a->job_sort + 1) % JS_COUNT;
        else
            a->job_dir = -a->job_dir;
        return true;
    }
    if (m->key == '\r' || m->key == '\n') {
        panel_default_action(a, m->w, m->h);
        return true;
    }

    height = pane_body(panes_of(m->w, m->h).mid).h;
    if (height < 1)
        height = 1;
    if (a->pane == 1) {
        if (a->sec == SEC_TCB)
            return tui_tree_key(&a->tcb_tree, m->key, height);
        if (a->sec == SEC_PS && a->ps_tree_mode)
            return tui_tree_key(&a->ps_tree, m->key, height);
        return tui_viewport_key(vp_of(a), m->key, vrows(a), height);
    }
    return false;
}

static void sys_fill(zsys *z, const char *host) {
    struct utsname u;

    if (uname(&u) == 0) {
        (void)snprintf(z->os, sizeof z->os, "%s %s", u.sysname, u.release);
        (void)snprintf(z->machine, sizeof z->machine, "%s", u.machine);
    }
    (void)snprintf(z->host, sizeof z->host, "%s", host);
}

static void run_tui(int interval) {
    static app a;
    tui t;
    tui_app ta;

    memset(&a, 0, sizeof a);
    if (gethostname(a.host, sizeof a.host - 1) != 0)
        (void)snprintf(a.host, sizeof a.host, "?");
    a.interval = interval;
    a.sto_open = true;
    a.sub_sort = SS_USED;
    a.sub_dir = -1;
    a.job_sort = JS_ASID;
    a.job_dir = 1;
    a.storage.cols = storage_cols;
    a.storage.ncols = 8;
    a.jobs.cols = job_cols;
    a.jobs.ncols = 5;
    a.pst.cols = ps_cols;
    a.pst.ncols = 6;
    a.fst.cols = fs_cols;
    a.fst.ncols = 7;

    if (!tui_open(&t)) {
        (void)fprintf(stderr, "ztop: -d needs a terminal\n");
        exit(1);
    }
    /* Activate EMCS immediately so real system log streams from launch. */
    if (console_opt)
        log_start(&a);
    collect(&a);

    memset(&ta, 0, sizeof ta);
    ta.model = &a;
    ta.update = update;
    ta.view = view;
    ta.tick_ms = interval * 1000;
    a.tapp = &ta;
    tui_run(&t, &ta);
    log_stop(&a); /* a signal can end the loop without the q path */
    tui_close(&t);
}

static void run_oneshot(unsigned mask, bool want_sys, bool want_jobs,
                        bool want_page, bool dump) {
    char host[65];
    bool printed = false;
    int rc = 0;
    int i;

    for (i = 0; i < 4; i++) {
        vsm_info v;

        if ((mask & (1u << i)) == 0)
            continue;
        if (!collect_area(&v, i + 1, dump)) {
            (void)fprintf(stderr, "ztop: %s: %s\n", area_name[i], v.err);
            rc = 1;
            continue;
        }
        if (printed)
            (void)printf("\n");
        print_area(&v);
        printed = true;
    }
    if (want_page) {
        zpage p;

        if (!zpage_read(&p)) {
            (void)fprintf(stderr, "ztop: paging is only available on z/OS\n");
            rc = 1;
        } else {
            if (printed)
                (void)printf("\n");
            print_page(&p);
            printed = true;
        }
    }
    if (want_sys || want_jobs) {
        zsys z;

        if (gethostname(host, sizeof host - 1) != 0)
            (void)snprintf(host, sizeof host, "?");
        host[sizeof host - 1] = '\0';
        if (!zsys_read(&z)) {
            (void)fprintf(stderr,
                          "ztop: system and jobs are only available on z/OS\n");
            rc = 1;
        } else {
            sys_fill(&z, host);
            if (printed)
                (void)printf("\n");
            if (want_sys)
                print_system(&z);
            if (want_jobs) {
                if (want_sys)
                    (void)printf("\n");
                print_jobs(&z);
            }
        }
    }
    exit(rc);
}

int main(int argc, char **argv) {
    unsigned mask = 0;
    bool dump = false;
    bool interactive = false;
    bool want_sys = false;
    bool want_jobs = false;
    bool want_page = false;
    int interval = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "-x") == 0) {
            dump = true;
        } else if (strcmp(argv[i], "-s") == 0) {
            want_sys = true;
        } else if (strcmp(argv[i], "-j") == 0) {
            want_jobs = true;
        } else if (strcmp(argv[i], "-p") == 0) {
            want_page = true;
        } else if (strcmp(argv[i], "-a") == 0) {
            if (i + 1 >= argc || !parse_areas(argv[++i], &mask)) {
                usage(stderr);
                return 2;
            }
        } else if (strncmp(argv[i], "-a", 2) == 0 && argv[i][2] != '\0') {
            if (!parse_areas(argv[i] + 2, &mask)) {
                usage(stderr);
                return 2;
            }
        } else if (strcmp(argv[i], "-c") == 0) {
            console_opt = true;
        } else if (strcmp(argv[i], "-d") == 0) {
            interactive = true;
            if (i + 1 < argc && argv[i + 1][0] >= '0' &&
                argv[i + 1][0] <= '9') {
                long secs = strtol(argv[++i], nullptr, 10);

                interval = secs < 1 ? 1 : secs > 60 ? 60 : (int)secs;
            }
        } else {
            usage(stderr);
            return 2;
        }
    }

#ifdef __MVS__
    /* Every mode takes the same 1 MB below the bar, before it does
     * anything: VSMLIST cannot address above 2 GB (see arena_get), and a
     * heap that differs by mode would make the leak report unreadable. */
    (void)arena_get();
#endif

    /* A bare `ztop` on a terminal is the full-screen view; anything that
     * selects a report, or a pipe, keeps the one-shot output. */
    if (!interactive && !dump && !want_sys && !want_jobs && !want_page &&
        mask == 0 && isatty(STDOUT_FILENO))
        interactive = true;

    if (interactive) {
        if (dump)
            (void)fprintf(stderr, "ztop: -x is ignored with -d\n");
        if (interval < 1)
            interval = 10;
        if (interval > 60)
            interval = 60;
        run_tui(interval);
    } else {
        if (mask == 0 && !want_sys && !want_jobs && !want_page)
            mask = 1u;
        run_oneshot(mask, want_sys, want_jobs, want_page, dump);
    }
    return 0;
}
